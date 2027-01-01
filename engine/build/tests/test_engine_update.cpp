// Engine-only runtime updates (<50 MB, byte-identical content, runnable player) and changed-derivation reporting (manual 28).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "listed_build.hpp"
#include "package_fixture.hpp"
#include "player_key_fixture.hpp"
#include "undrawn_runtime.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/hash.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/patch.hpp"
#include "jage/build/player_key.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

constexpr std::uint64_t kMB = 1000 * 1000;

j::Value parse_json(std::string_view text) {
    j::Value v;
    j::ParseError err;
    JAGE_CHECK(j::parse(text, v, err));
    return v;
}

std::vector<std::pair<std::string, std::string>> home_env(const std::string& home) {
    return {{"JAGE_BATCH", "1"}, {"HOME", home}, {"USERPROFILE", home}, {"JAGE_USER_CACHE_DIR", p::join(home, "cache")}, {"JAGE_USER_DATA_DIR", p::join(home, "data")}};
}

std::vector<std::uint8_t> tone_wav(std::uint32_t hz, double seconds) {
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds * 48000.0);
    const std::uint32_t data = frames * 2;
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
        const std::uint32_t phase = (f * hz) % 48000u;
        u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(phase < 24000u ? 6000 : -6000)));
    }
    return w;
}

std::string make_audio_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "EngineUpdateTest", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sfx")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sfx/beep.wav"), tone_wav(440u, 0.25)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sfx/chime.wav"), tone_wav(880u, 0.25)));
    b::testing::list_sources(root);
    return root;
}

std::string make_standin_runtime(const std::string& root, std::string_view platform, std::string_view version, std::string_view commit, const std::vector<std::uint8_t>& player_bytes) {
    JAGE_CHECK(p::create_directories(root));
    const std::string rt_json = "{\"platform\": \"" + std::string(platform) + "\", \"commit\": \"" + std::string(commit) +
                                "\", \"version\": \"" + std::string(version) + "\"}\n";
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), rt_json));
    JAGE_CHECK(p::write_text(p::join(root, "runtime-notices.json"), "{\"version\":1,\"platform\":\"" + std::string(platform) + R"(","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    const std::string exe = platform == "windows" ? "jage-player.exe" : "jage-player";
    JAGE_CHECK(p::write_file(p::join(root, exe), player_bytes));
    return root;
}

// this engine's own runtime, the only one whose shaders and formats this jage knows
std::string own_runtime(const std::string& root, std::string_view platform, const std::vector<std::uint8_t>& player_bytes) {
    return make_standin_runtime(root, platform, b::engine_version_name(), b::engine_commit_name(), player_bytes);
}

void copy_tree(const std::string& from, const std::string& to) {
    JAGE_CHECK(p::create_directories(to));
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(from, entries));
    for (const p::FileInfo& e : entries) {
        if (e.name.empty() || e.name[0] == '.') continue;
        const std::string src = p::join(from, e.name);
        const std::string dst = p::join(to, e.name);
        if (e.directory) {
            copy_tree(src, dst);
        } else {
            JAGE_CHECK(p::copy_file(src, dst));
            if (p::is_executable(src)) JAGE_CHECK(p::set_executable(dst));
        }
    }
}

std::string layout_of(const std::string& build_root) {
    if (p::exists(p::join(build_root, "manifest.json"))) return build_root;
    std::vector<p::FileInfo> entries;
    if (p::list_directory(build_root, entries)) {
        for (const p::FileInfo& e : entries) {
            if (!e.directory || !e.name.ends_with(".app")) continue;
            const std::string res = p::join(p::join(p::join(build_root, e.name), "Contents"), "Resources");
            if (p::exists(p::join(res, "manifest.json"))) return res;
        }
    }
    return build_root;
}

// The manifest of a finished build changed and signed again, as another engine would have written it.
void edit_manifest(const std::string& build_root, const std::function<void(j::Value&)>& change) {
    const std::string folder = layout_of(build_root);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(folder, "manifest.json"), text));
    j::Value m = parse_json(text);
    change(m);
    text = j::write(m) + "\n";
    JAGE_CHECK(p::write_text(p::join(folder, "manifest.json"), text) &&
               p::write_text(p::join(folder, "manifest.sig"), b::SigningKey::development().sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
}

j::Value listed_file(const std::string& path, const char* cls, const std::vector<std::uint8_t>& bytes) {
    return j::Value(j::Object{{"path", j::Value(path)}, {"class", j::Value(cls)}, {"size", j::Value(static_cast<std::uint64_t>(bytes.size()))}, {"hash", j::Value(jage::core::sha256(bytes).hex())}});
}

// One more pack with one package in a finished build, listed with the members the build itself gives its packs and packages.
void add_pack(const std::string& build_root, const std::string& name, const std::string& virtual_path, const std::string& text) {
    const std::vector<std::uint8_t> bytes(text.begin(), text.end());
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    const std::vector<b::PackageInput> packages{{hash, bytes, b::Compression::None, nullptr}};
    std::vector<b::PackEntry> entries;
    const std::vector<std::uint8_t> pack_bytes = b::write_pack(packages, 1024 * 1024, nullptr, entries);
    const std::string file = "packs/" + name + ".jagepack";
    b::Pack pack;
    std::string error;
    JAGE_CHECK(pack.open_bytes(pack_bytes, error) && p::write_file(p::join(layout_of(build_root), file), pack_bytes));
    edit_manifest(build_root, [&](j::Value& m) {
        j::Array& packs = m.find("packs")->as_array();
        j::Array& content = m.find("content")->as_array();
        JAGE_CHECK(!packs.empty() && !content.empty());
        if (packs.empty() || content.empty()) return;
        j::Value listed = packs.front(), package = content.front();
        listed.set("name", j::Value(name));
        listed.set("file", j::Value(file));
        listed.set("size", j::Value(static_cast<std::uint64_t>(pack_bytes.size())));
        listed.set("table", j::Value(pack.table_hash().hex()));
        listed.set("packages", j::Value(std::uint64_t{1}));
        package.set("path", j::Value(virtual_path));
        package.set("hash", j::Value(hash.hex()));
        package.set("size", j::Value(static_cast<std::uint64_t>(bytes.size())));
        package.set("pack", j::Value(static_cast<std::int64_t>(packs.size())));
        packs.push_back(std::move(listed));
        content.push_back(std::move(package));
        m.find("files")->as_array().push_back(listed_file(file, "content", pack_bytes));
    });
}

std::map<std::string, std::string> pack_hashes(const std::string& build_root) {
    std::map<std::string, std::string> out;
    const std::string packs_dir = p::join(layout_of(build_root), "packs");
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(packs_dir, entries));
    for (const p::FileInfo& e : entries) {
        if (e.directory || e.name.empty() || e.name[0] == '.') continue;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(packs_dir, e.name), bytes));
        out.emplace(e.name, jage::core::sha256(bytes).hex());
    }
    return out;
}

}  // namespace

JAGE_TEST(engine_update, engine_only_runtime_update_stays_under_50_mb_preserves_content_and_runs) {
    namespace pf = package_fixture;
    JAGE_CHECK(p::exists(p::join(JAGE_PLAYER_RUNTIME_DIR, "runtime.json")));
    const jage::test::TempDir dir_tmp("engine-update-real", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_audio_project(p::join(dir, "project"));
    const std::string home = p::join(dir, "home");
    const std::string built = p::join(dir, "built");
    const std::string updated = p::join(dir, "updated");
    const std::string index_file = p::join(dir, "release-index.json");
    JAGE_CHECK(p::create_directories(home));

    const std::string rt_v1 = b::testing::undrawn_runtime(JAGE_PLAYER_RUNTIME_DIR, p::join(dir, "runtime-v1"));
    const p::ProcessResult build_res = pf::cli({"build", project, "--platform", b::host_platform(), "--out", built, "--runtime", rt_v1, "--json"}, home_env(home));
    if (build_res.exit_code != 0) std::printf("    build failed (%d): %s\n", build_res.exit_code, (build_res.stdout_text + build_res.stderr_text).substr(0, 1200).c_str());
    JAGE_CHECK(build_res.exit_code == 0);
    const j::Value build_report = parse_json(build_res.stdout_text);
    const std::string built_exe = build_report.find("executable") != nullptr ? build_report.find("executable")->as_string() : std::string();
    JAGE_CHECK(!built_exe.empty() && built_exe.starts_with(built + "/"));

    const p::ProcessResult idx_res = pf::cli({"patch", "index", built, "--out", index_file}, home_env(home));
    JAGE_CHECK(idx_res.exit_code == 0 && p::exists(index_file));
    b::ChunkIndex saved_index;
    std::string error;
    JAGE_CHECK(b::index_build(index_file, 0, saved_index, error));
    JAGE_CHECK(saved_index.derivations.size() >= 2);
    const auto has_audio_input = [&](std::string_view inp) {
        return std::any_of(saved_index.derivations.begin(), saved_index.derivations.end(), [&](const b::DerivationRef& d) {
            return d.deriver == "audio" && d.version == jage::assets::kAudioEncoderVersion &&
                   std::find(d.inputs.begin(), d.inputs.end(), inp) != d.inputs.end();
        });
    };
    JAGE_CHECK(has_audio_input("assets/sfx/beep.wav") && has_audio_input("assets/sfx/chime.wav"));

    const std::map<std::string, std::string> before_packs = pack_hashes(built);
    JAGE_CHECK(!before_packs.empty());
    std::string before_manifest_text;
    JAGE_CHECK(p::read_text(p::join(layout_of(built), "manifest.json"), before_manifest_text));
    const j::Value before_manifest = parse_json(before_manifest_text);

    // Bug: an update put the runtime's server player and its debug files into the client.
    const std::string rt_v2 = p::join(dir, "runtime-v2");
    copy_tree(rt_v1, rt_v2);
    JAGE_CHECK(p::create_directories(p::join(rt_v2, "server")) && p::create_directories(p::join(rt_v2, "symbols")));
    JAGE_CHECK(p::write_text(p::join(rt_v2, "server/server-only.txt"), "server\n") && p::write_text(p::join(rt_v2, "symbols/player.debug"), "debug\n"));
    std::vector<std::uint8_t> patch_data(4096, 0x3cu);
    JAGE_CHECK(p::write_file(p::join(rt_v2, "runtime-patch.dat"), patch_data));

    const p::ProcessResult upd_res = pf::cli({"patch", "runtime", built, "--runtime", rt_v2, "--out", updated, "--json"}, home_env(home));
    if (upd_res.exit_code != 0) std::printf("    patch runtime failed (%d): %s\n", upd_res.exit_code, (upd_res.stdout_text + upd_res.stderr_text).c_str());
    JAGE_CHECK(upd_res.exit_code == 0);
    const j::Value upd_report = parse_json(upd_res.stdout_text);
    JAGE_CHECK(upd_report.find("before_build") != nullptr && upd_report.find("after_build") != nullptr);
    JAGE_CHECK(upd_report.find("before_build")->as_string() != upd_report.find("after_build")->as_string());
    JAGE_CHECK(!p::exists(p::join(layout_of(updated), "server")) && !p::exists(p::join(layout_of(updated), "server-only.txt")) && !p::exists(p::join(layout_of(updated), "symbols")));
    JAGE_CHECK(p::exists(p::join(layout_of(updated), "runtime-patch.dat")));

    b::VerifyReport verified;
    JAGE_CHECK(b::verify_build(updated, b::SigningKey::development().public_hex(), verified, error));
    if (!verified.mismatches.empty()) std::printf("    verify mismatch: %s\n", verified.mismatches.front().c_str());
    JAGE_CHECK(verified.mismatches.empty());

    // Every content pack file stays byte-for-byte identical.
    const std::map<std::string, std::string> after_packs = pack_hashes(updated);
    JAGE_CHECK(after_packs == before_packs);
    std::string after_manifest_text;
    JAGE_CHECK(p::read_text(p::join(layout_of(updated), "manifest.json"), after_manifest_text));
    const j::Value after_manifest = parse_json(after_manifest_text);
    JAGE_CHECK(before_manifest.find("identity")->find("content")->as_string() == after_manifest.find("identity")->find("content")->as_string());
    JAGE_CHECK(before_manifest.find("identity")->find("code")->as_string() == after_manifest.find("identity")->find("code")->as_string());

    // Compare the saved release index against the updated package.
    b::ChunkIndex next_index;
    JAGE_CHECK(b::index_build(updated, saved_index.chunk, next_index, error));
    b::PatchReport pr;
    JAGE_CHECK(b::estimate_patch(saved_index, next_index, updated, b::Store::steam(), pr, error));
    JAGE_CHECK(pr.within_budget && pr.engine_only_ok());
    JAGE_CHECK(pr.runtime > 0 && pr.runtime + pr.meta < 50 * kMB);
    JAGE_CHECK(pr.code == 0 && pr.content == 0 && pr.changed_content == 0);
    JAGE_CHECK(pr.changed_packages.empty() && pr.changed_derivations.empty() && pr.affected_inputs.empty());

    const p::ProcessResult est_res = pf::cli({"patch", "estimate", "--base", index_file, "--new", updated, "--engine-only", "--json"}, home_env(home));
    JAGE_CHECK(est_res.exit_code == 0);
    const j::Value est_json = parse_json(est_res.stdout_text);
    JAGE_CHECK(est_json.find("engine_only_ok") != nullptr && est_json.find("engine_only_ok")->as_bool());
    JAGE_CHECK(est_json.find("within_budget") != nullptr && est_json.find("within_budget")->as_bool());
    JAGE_CHECK(est_json.find("changed_derivations") != nullptr && est_json.find("changed_derivations")->as_array().empty());
    JAGE_CHECK(est_json.find("affected_inputs") != nullptr && est_json.find("affected_inputs")->as_array().empty());

    // Bug: an application named by its own path was swapped in with the old build id and a seal that no longer covered its manifest.
    if (b::host_platform() == "macos") {
        const auto plist_text = [&](const std::string& app, const std::string& key) {
            std::string plist;
            JAGE_CHECK(p::read_text(p::join(app, "Contents/Info.plist"), plist));
            const std::string open = "<key>" + key + "</key>\n\t<string>";
            const std::size_t at = plist.find(open);
            return at == std::string::npos ? std::string() : plist.substr(at + open.size(), plist.find("</string>", at) - at - open.size());
        };
        const auto sealed = [&](const std::string& app, const b::RuntimeUpdateReport& r) {
            const std::vector<std::string_view> verify = {"--verify", "--strict", "--deep", app};
            p::ProcessResult seal;
            JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", verify, seal));
            if (seal.exit_code != 0) std::printf("    codesign: %s\n", seal.stderr_text.c_str());
            std::string name;
            std::vector<std::uint8_t> program;
            JAGE_CHECK(seal.exit_code == 0 && b::bundle_executable(app, name, error) && p::read_file(p::join(app, "Contents/MacOS/" + name), program));
            JAGE_CHECK(plist_text(app, "JageBuildId") == r.after_build.substr(0, 12) && plist_text(app, "JAGEEngineVersion") == r.after_engine);
            JAGE_CHECK(plist_text(app, "LSMinimumSystemVersion") == b::bundle_minimum_system(program));
        };
        const std::string app = b::bundle_of_layout(layout_of(built)), moved = p::join(dir, "moved/Other Name.app");
        JAGE_CHECK(!app.empty());
        // as a build of an earlier engine for an earlier macOS left them
        std::string plist;
        JAGE_CHECK(p::read_text(p::join(app, "Contents/Info.plist"), plist));
        for (const auto& [key, earlier] : {std::pair<std::string, std::string>{"JAGEEngineVersion", "0.0.1+earlier"}, std::pair<std::string, std::string>{"LSMinimumSystemVersion", "9.5"}}) {
            const std::string now = plist_text(app, key);
            const std::size_t at = plist.find(">" + now + "<", plist.find("<key>" + key + "</key>"));
            JAGE_CHECK(!now.empty() && at != std::string::npos);
            if (at != std::string::npos) plist.replace(at + 1, now.size(), earlier);
        }
        JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"), plist));
        const auto notices = [&](const std::string& folder) {
            std::string text;
            JAGE_CHECK(p::read_text(p::join(folder, "THIRD_PARTY_NOTICES.txt"), text));
            return text;
        };
        const std::string earlier_notices = "the notices of the earlier runtime\n";
        JAGE_CHECK(p::write_text(p::join(built, "THIRD_PARTY_NOTICES.txt"), earlier_notices) && p::write_text(p::join(layout_of(built), "THIRD_PARTY_NOTICES.txt"), earlier_notices));
        b::RuntimeUpdateReport app_rep;
        JAGE_CHECK(!b::update_build_runtime(app, rt_v2, p::join(dir, "moved/plain"), b::SigningKey::development(), app_rep, error) && error.find("--out names one too") != std::string::npos);
        JAGE_CHECK(!b::update_build_runtime(layout_of(built), rt_v2, "", b::SigningKey::development(), app_rep, error) && error.find("name " + app + " itself") != std::string::npos);
        JAGE_CHECK(b::update_build_runtime(app, rt_v2, moved, b::SigningKey::development(), app_rep, error));
        const std::string folder = p::join(dir, "folder-out");
        b::RuntimeUpdateReport folder_rep;
        JAGE_CHECK(b::update_build_runtime(built, rt_v2, folder, b::SigningKey::development(), folder_rep, error));
        sealed(moved, app_rep);
        JAGE_CHECK(b::update_build_runtime(app, rt_v2, "", b::SigningKey::development(), app_rep, error));
        sealed(app, app_rep);
        // Bug: the notices beside the application stayed those of the earlier runtime.
        JAGE_CHECK(notices(built) == notices(layout_of(built)) && notices(built) != earlier_notices && notices(p::join(moved, "Contents/Resources")) == notices(built));
        JAGE_CHECK(notices(folder) == notices(built));
        JAGE_CHECK(p::exists(p::join(built, ".jage-build")));
    }

    // Verify the updated built player actually starts and runs cleanly.
    const std::string rel_exe = built_exe.substr(built.size() + 1);
    const std::string updated_exe = p::join(updated, rel_exe);
    const std::string player_home = p::join(dir, "player-home");
    JAGE_CHECK(p::create_directories(player_home));
    const std::vector<std::string_view> run_args = {"--headless", "--frames", "1"};
    p::ProcessResult ran;
    const std::vector<std::pair<std::string, std::string>> run_env = home_env(player_home);
    JAGE_CHECK(p::run_process(p::ProgramClass::ProjectCode, updated_exe, run_args, ran, {}, run_env));
    if (ran.exit_code != 0) std::printf("    updated player exited %d: %s\n", ran.exit_code, (ran.stdout_text + ran.stderr_text).substr(0, 800).c_str());
    JAGE_CHECK(ran.exit_code == 0);
}

JAGE_TEST(engine_update, oversized_runtime_and_incompatible_updates_are_refused) {
    namespace pf = package_fixture;
    const jage::test::TempDir dir_tmp("engine-update-gates", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_audio_project(p::join(dir, "project"));
    const std::string home = p::join(dir, "home");
    JAGE_CHECK(p::create_directories(home));

    const std::vector<std::uint8_t> base_player = player_key_fixture::elf_player(1, 100000);
    const std::string rt_base = own_runtime(p::join(dir, "rt-base"), "linux", base_player);
    b::BuildOptions bo;
    bo.project = project;
    bo.platform = "linux";
    bo.out = p::join(dir, "v1");
    bo.runtime = rt_base;
    b::BuildResult br;
    std::string error;
    JAGE_CHECK(b::testing::listed_build(bo, br, error));

    b::ChunkIndex base_idx;
    JAGE_CHECK(b::index_build(bo.out, 0, base_idx, error));
    const std::string base_idx_file = p::join(dir, "v1.idx");
    JAGE_CHECK(p::write_text(base_idx_file, j::write(b::index_json(base_idx)) + "\n"));

    // 1) Runtime delta > 50 MB fails the 50 MB budget and --engine-only gate.
    const std::string rt_big = own_runtime(p::join(dir, "rt-big"), "linux", base_player);
    std::vector<std::uint8_t> huge(51 * kMB);
    std::uint32_t rng = 0x12345678u;
    for (std::uint8_t& byte : huge) {
        rng = rng * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(rng >> 24);
    }
    JAGE_CHECK(p::write_file(p::join(rt_big, "huge-runtime.bin"), huge));
    b::RuntimeUpdateReport big_rep;
    const std::string big_out = p::join(dir, "v2-big");
    JAGE_CHECK(b::update_build_runtime(bo.out, rt_big, big_out, b::SigningKey::development(), big_rep, error));
    b::ChunkIndex big_idx;
    JAGE_CHECK(b::index_build(big_out, base_idx.chunk, big_idx, error));
    b::PatchReport big_pr;
    JAGE_CHECK(b::estimate_patch(base_idx, big_idx, big_out, b::Store::steam(), big_pr, error));
    JAGE_CHECK(!big_pr.within_budget && !big_pr.engine_only_ok());
    const bool rt_budget_exceeded = std::any_of(big_pr.budgets.begin(), big_pr.budgets.end(), [](const b::Budget& bg) {
        return bg.name == "runtime" && bg.applies && bg.measured > bg.limit;
    });
    JAGE_CHECK(rt_budget_exceeded);
    const p::ProcessResult big_cli = pf::cli({"patch", "estimate", "--base", base_idx_file, "--new", big_out, "--engine-only", "--json"}, home_env(home));
    JAGE_CHECK(big_cli.exit_code == 1);

    // 2) Wrong platform and wrong signing key are refused without writing output.
    const std::string rt_wrong_plat = make_standin_runtime(p::join(dir, "rt-win"), "windows", b::engine_version_name(), "win01", base_player);
    b::RuntimeUpdateReport bad_rep;
    const std::string untouched = p::join(dir, "never-written");
    JAGE_CHECK(!b::update_build_runtime(bo.out, rt_wrong_plat, untouched, b::SigningKey::development(), bad_rep, error) && error.find("windows") != std::string::npos);
    JAGE_CHECK(!p::exists(untouched));
    b::SigningKey other_key;
    JAGE_CHECK(b::SigningKey::from_hex("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", other_key));
    JAGE_CHECK(!b::update_build_runtime(bo.out, rt_base, untouched, other_key, bad_rep, error) && error.find("not signed with this key") != std::string::npos);
    JAGE_CHECK(!p::exists(untouched));

    // 3) Minor-version bump with native game code is refused; patch-version bump succeeds.
    const std::string abi_build = p::join(dir, "abi-build");
    JAGE_CHECK(p::create_directories(p::join(abi_build, "game")));
    const std::vector<std::uint8_t> game_lib(512, 0x22u);
    JAGE_CHECK(p::write_file(p::join(abi_build, "jage-player"), base_player));
    JAGE_CHECK(p::write_file(p::join(abi_build, "game/JageGame.so"), game_lib));
    const j::Value abi_manifest(j::Object{
        {"format", j::Value("jage-build")}, {"version", j::Value(b::kManifestVersion)}, {"signing", j::Value("development")}, {"framework", j::Value(false)},
        {"identity", j::Value(j::Object{{"build", j::Value("abi-base")}, {"platform", j::Value("linux")}, {"engine", j::Value("0.1.0+aaa")},
                                        {"runtime", j::Value("")}, {"code", j::Value("")}, {"content", j::Value("")}})},
        {"player", j::Value(j::Object{{"game", j::Value("game/JageGame.so")}})},
        {"files", j::Value(j::Array{
            j::Value(j::Object{{"path", j::Value("game/JageGame.so")}, {"class", j::Value("code")}, {"size", j::Value(static_cast<std::uint64_t>(game_lib.size()))}, {"hash", j::Value(jage::core::sha256(game_lib).hex())}}),
            j::Value(j::Object{{"path", j::Value("jage-player")}, {"class", j::Value("runtime")}, {"size", j::Value(static_cast<std::uint64_t>(base_player.size()))}, {"hash", j::Value(jage::core::sha256(base_player).hex())}})
        })},
        {"packs", j::Value(j::Array{})}, {"content", j::Value(j::Array{})}
    });
    const std::string abi_text = j::write(abi_manifest) + "\n";
    const b::SigningKey dev_key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(abi_build, "manifest.json"), abi_text));
    JAGE_CHECK(p::write_text(p::join(abi_build, "manifest.sig"), dev_key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(abi_text.data()), abi_text.size())) + "\n"));
    const std::string rt_minor = make_standin_runtime(p::join(dir, "rt-minor"), "linux", "0.2.0", "bbb", base_player);
    JAGE_CHECK(!b::update_build_runtime(abi_build, rt_minor, p::join(dir, "abi-bad"), dev_key, bad_rep, error) && error.find("minor version") != std::string::npos);
    const std::string rt_patch = make_standin_runtime(p::join(dir, "rt-patch"), "linux", "0.1.1", "bbb", base_player);
    b::RuntimeUpdateReport ok_rep;
    JAGE_CHECK(b::update_build_runtime(abi_build, rt_patch, p::join(dir, "abi-ok"), dev_key, ok_rep, error) && ok_rep.before_engine == "0.1.0+aaa" && ok_rep.after_engine == "0.1.1+bbb" &&
               p::exists(p::join(dir, "abi-ok/jage-player")));  // the name the older build had

    // 4) Release build with an unkeyed player slot receives the release public key on runtime update.
    b::BuildOptions rel_bo = bo;
    rel_bo.out = p::join(dir, "rel-v1");
    rel_bo.release = true;
    rel_bo.signing_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    b::BuildResult rel_br;
    JAGE_CHECK(b::testing::listed_build(rel_bo, rel_br, error));
    const std::string rt_rel2 = own_runtime(p::join(dir, "rt-rel2"), "linux", player_key_fixture::elf_player(1, 120000));
    b::RuntimeUpdateReport rel_rep;
    const std::string rel_v2 = p::join(dir, "rel-v2");
    JAGE_CHECK(b::update_build_runtime(rel_bo.out, rt_rel2, rel_v2, other_key, rel_rep, error));
    std::vector<std::uint8_t> keyed_player;
    JAGE_CHECK(p::read_file(p::join(rel_v2, "EngineUpdateTest"), keyed_player));
    std::string baked;
    JAGE_CHECK(b::read_player_key(keyed_player, baked) && baked == other_key.public_hex());
    b::VerifyReport rel_ver;
    JAGE_CHECK(b::verify_build(rel_v2, other_key.public_hex(), rel_ver, error) && rel_ver.mismatches.empty());
}

JAGE_TEST(engine_update, changed_derivation_is_detected_and_reports_exact_affected_inputs) {
    namespace pf = package_fixture;
    const jage::test::TempDir dir_tmp("engine-update-deriv", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_audio_project(p::join(dir, "project"));
    const std::string home = p::join(dir, "home");
    JAGE_CHECK(p::create_directories(home));

    const std::string rt = own_runtime(p::join(dir, "rt"), "linux", player_key_fixture::elf_player(1, 65536));
    b::BuildOptions bo;
    bo.project = project;
    bo.platform = "linux";
    bo.out = p::join(dir, "v1");
    bo.runtime = rt;
    b::BuildResult br;
    std::string error;
    JAGE_CHECK(b::testing::listed_build(bo, br, error));

    b::ChunkIndex raw_idx, base_idx;
    JAGE_CHECK(b::index_build(bo.out, 0, raw_idx, error));
    JAGE_CHECK(b::index_from_json(b::index_json(raw_idx), base_idx, error));
    JAGE_CHECK(base_idx.derivations.size() == 2);

    const std::string base_file = p::join(dir, "base.idx");
    JAGE_CHECK(p::write_text(base_file, j::write(b::index_json(base_idx)) + "\n"));

    // Case A: Pin one changed derivation (beep.wav only); sibling chime.wav stays untouched.
    b::ChunkIndex next_idx = base_idx;
    bool mutated = false;
    std::string old_beep_path;
    const std::string new_beep_path = "cache/derived/ff/ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
    const std::string new_beep_hash = jage::core::sha256(std::string_view("changed-audio-blob-vnext")).hex();
    for (b::DerivationRef& d : next_idx.derivations) {
        if (d.deriver == "audio" && std::find(d.inputs.begin(), d.inputs.end(), "assets/sfx/beep.wav") != d.inputs.end()) {
            old_beep_path = d.path;
            d.path = new_beep_path;
            d.version += 1;
            d.hash = new_beep_hash;
            mutated = true;
            break;
        }
    }
    JAGE_CHECK(mutated && !old_beep_path.empty());
    for (b::ContentRef& c : next_idx.content) {
        if (c.path == old_beep_path) {
            c.path = new_beep_path;
            c.hash = new_beep_hash;
            break;
        }
    }
    for (b::ChunkedFile& f : next_idx.files) {
        if (f.cls == "content" && !f.chunks.empty()) {
            f.hash = jage::core::sha256(std::string_view("changed-pack-hash"));
            f.chunks[0] = jage::core::sha256(std::string_view("changed-pack-chunk-0"));
            break;
        }
    }
    const std::string next_file = p::join(dir, "next.idx");
    JAGE_CHECK(p::write_text(next_file, j::write(b::index_json(next_idx)) + "\n"));

    b::PatchReport pr;
    JAGE_CHECK(b::estimate_patch(base_idx, next_idx, {}, b::Store::steam(), pr, error));
    JAGE_CHECK(!pr.engine_only_ok());
    JAGE_CHECK(pr.changed_derivations.size() == 1);
    JAGE_CHECK(pr.changed_derivations[0].deriver == "audio");
    JAGE_CHECK(pr.changed_derivations[0].before_version == jage::assets::kAudioEncoderVersion);
    JAGE_CHECK(pr.changed_derivations[0].after_version == jage::assets::kAudioEncoderVersion + 1);
    JAGE_CHECK(pr.affected_inputs == std::vector<std::string>{"assets/sfx/beep.wav"});
    const std::string text = pr.text();
    JAGE_CHECK(text.find("changed derivation audio") != std::string::npos);
    JAGE_CHECK(text.find("assets/sfx/beep.wav") != std::string::npos);
    JAGE_CHECK(text.find("chime.wav") == std::string::npos);

    const p::ProcessResult cli_fail = pf::cli({"patch", "estimate", "--base", base_file, "--new", next_file, "--engine-only", "--json"}, home_env(home));
    JAGE_CHECK(cli_fail.exit_code == 1);
    const j::Value cli_json = parse_json(cli_fail.stdout_text);
    JAGE_CHECK(cli_json.find("engine_only_ok") != nullptr && !cli_json.find("engine_only_ok")->as_bool());
    JAGE_CHECK(cli_json.find("affected_inputs") != nullptr && cli_json.find("affected_inputs")->as_array().size() == 1 &&
               cli_json.find("affected_inputs")->as_array()[0].as_string() == "assets/sfx/beep.wav");

    // Case B: Predict content delta and affected inputs before rebuilding from declared changed derivers.
    const std::vector<std::string> audio_only{"audio"};
    b::PatchReport pred;
    JAGE_CHECK(b::predict_derivation_delta(base_idx, audio_only, b::Store::steam(), pred, error));
    JAGE_CHECK(pred.changed_derivations.size() == 2);
    JAGE_CHECK(pred.affected_inputs == (std::vector<std::string>{"assets/sfx/beep.wav", "assets/sfx/chime.wav"}));
    JAGE_CHECK(pred.changed_content > 0 && pred.content == pred.changed_content && !pred.packs.empty() && pred.within_budget);

    const p::ProcessResult cli_pred = pf::cli({"patch", "estimate", "--base", base_file, "--changed-deriver", "audio", "--json"}, home_env(home));
    JAGE_CHECK(cli_pred.exit_code == 0);
    const j::Value pred_json = parse_json(cli_pred.stdout_text);
    JAGE_CHECK(pred_json.find("affected_inputs") != nullptr && pred_json.find("affected_inputs")->as_array().size() == 2);

    const std::vector<std::string> unaffected{"impostor"};
    b::PatchReport empty_pred;
    JAGE_CHECK(b::predict_derivation_delta(base_idx, unaffected, b::Store::steam(), empty_pred, error));
    JAGE_CHECK(empty_pred.changed_derivations.empty() && empty_pred.affected_inputs.empty() && empty_pred.download == 0 && empty_pred.engine_only_ok());

    // Bug: a name nobody knows and a base without the list cost 0 bytes, and a base from before the list had every blob changed.
    const std::vector<std::string> misspelt{"audoi"};
    JAGE_CHECK(!b::predict_derivation_delta(base_idx, misspelt, b::Store::steam(), empty_pred, error) && error.find("\"audoi\"") != std::string::npos && error.find("audio, ") != std::string::npos);
    JAGE_CHECK(pf::cli({"patch", "estimate", "--base", base_file, "--changed-deriver", "audoi", "--json"}, home_env(home)).exit_code == 2);
    b::ChunkIndex before_list = base_idx, reread;
    before_list.derivations.clear();
    before_list.derivations_listed = false;
    JAGE_CHECK(b::index_from_json(b::index_json(before_list), reread, error) && !reread.derivations_listed);
    JAGE_CHECK(!b::predict_derivation_delta(reread, audio_only, b::Store::steam(), empty_pred, error) && error.find("recorded no derivations") != std::string::npos);
    JAGE_CHECK(b::estimate_patch(reread, base_idx, {}, b::Store::steam(), empty_pred, error) && empty_pred.changed_derivations.empty() && empty_pred.engine_only_ok());
    JAGE_CHECK(std::ranges::any_of(empty_pred.notes, [](const std::string& n) { return n.find("the base is of an engine that recorded none") != std::string::npos; }));

    // Case C: Untrusted chunk index with malformed derivations is refused cleanly.
    const j::Value bad_doc = parse_json(R"({"format":"jage-chunks","chunk":1048576,"files":[],"content":[],"derivations":[{"path":"x","deriver":"audio","version":"bad","inputs":[],"hash":"0","size":1}]})");
    b::ChunkIndex bad_idx;
    JAGE_CHECK(!b::index_from_json(bad_doc, bad_idx, error) && error.find("version") != std::string::npos);
}

JAGE_TEST(engine_update, shader_pack_mismatch_legacy_framework_atomic_swap_and_guards) {
    const jage::test::TempDir dir_tmp("engine-update-guards", false);
    const std::string& dir = dir_tmp.path();
    const b::SigningKey dev_key = b::SigningKey::development();
    const std::vector<std::uint8_t> base_player = player_key_fixture::elf_player(1, 65536);
    const std::vector<std::uint8_t> fw_player = player_key_fixture::elf_player(9, 65536);
    std::string error;

    // Bug: hand-written manifests hid that the update read the packs' names and places by members no build writes, and refused every drawn game.
    const std::string project = make_audio_project(p::join(dir, "project"));
    const std::string rt_built = own_runtime(p::join(dir, "rt-built"), "linux", base_player);
    JAGE_CHECK(p::create_directories(p::join(rt_built, "framework")) && p::write_file(p::join(rt_built, "framework/jage-player"), player_key_fixture::elf_player(1, 60000)));
    const auto build_into = [&](const std::string& out) {
        b::BuildOptions bo;
        bo.project = project;
        bo.platform = "linux";
        bo.out = out;
        bo.runtime = rt_built;
        b::BuildResult br;
        const bool ok = b::testing::listed_build(bo, br, error);
        if (!ok) std::printf("    build failed: %s\n", error.c_str());
        JAGE_CHECK(ok);
        // a build takes its own engine's runtime alone, so the earlier engine is written into the finished one
        if (ok) edit_manifest(out, [](j::Value& m) { m.find("identity")->set("engine", j::Value(b::engine_version_name() + "+earlier01")); });
        return ok;
    };
    const std::string built = p::join(dir, "built");
    if (!build_into(built)) return;

    // 1) Precompiled shader pack: modifying an engine shader in the new runtime is refused cleanly.
    const std::string shader_src = "// engine shader v1\nfloat main_v() { return 1.0; }\n";
    const auto shader_build = [&](const std::string& folder, std::string_view compiler, std::uint32_t mesh_version, bool sources = true) {
        copy_tree(built, folder);
        if (sources) {
            JAGE_CHECK(p::create_directories(p::join(folder, "shaders")) && p::write_text(p::join(folder, "shaders/common.slang"), shader_src));
        } else {
            add_pack(folder, "jage.list", "cache/shaders/engine-shaders.json", j::write(j::Value(j::Object{{"files", j::Value(j::Array{listed_file("shaders/common.slang", "runtime", {shader_src.begin(), shader_src.end()})})}})));
        }
        char source_key[17];
        std::snprintf(source_key, sizeof source_key, "%016llx", static_cast<unsigned long long>(jage::core::fnv1a64(shader_src)));
        const j::Value inputs(j::Array{j::Value(j::Object{{"name", j::Value("compiler")}, {"value", j::Value(std::string(compiler))}}),
                                       j::Value(j::Object{{"name", j::Value("source lib:common.slang")}, {"value", j::Value(std::string(source_key))}})});
        const j::Value entry(j::Object{{"request", j::Value("lib:common.slang vs")}, {"key", j::Value("0000000000000001")}, {"inputs", inputs}});
        add_pack(folder, "jage.shaders", "cache/shaders/key-inputs.json", j::write(j::Value(j::Object{{"entries", j::Value(j::Array{entry})}})));
        edit_manifest(folder, [&](j::Value& m) {
            if (sources) m.find("files")->as_array().push_back(listed_file("shaders/common.slang", "runtime", {shader_src.begin(), shader_src.end()}));
            j::Array& derived = m.find("derivations")->as_array();
            JAGE_CHECK(!derived.empty());
            if (derived.empty()) return;
            j::Value mesh = derived.front();
            mesh.set("path", j::Value("cache/derived/aa/aa"));
            mesh.set("deriver", j::Value("mesh"));
            mesh.set("version", j::Value(static_cast<std::uint64_t>(mesh_version)));
            derived.push_back(std::move(mesh));
        });
    };
    const std::string sh_build = p::join(dir, "sh-build");
    shader_build(sh_build, jage::shaders::slang_version(), jage::assets::kMeshEncoderVersion);

    // The same shaders under a new player succeed.
    const std::string rt_sh_ok = own_runtime(p::join(dir, "rt-sh-ok"), "linux", player_key_fixture::elf_player(2, 65536));
    JAGE_CHECK(p::create_directories(p::join(rt_sh_ok, "shaders")));
    JAGE_CHECK(p::write_text(p::join(rt_sh_ok, "shaders/common.slang"), shader_src));
    b::RuntimeUpdateReport sh_rep;
    const bool sh_updated = b::update_build_runtime(sh_build, rt_sh_ok, p::join(dir, "sh-ok"), dev_key, sh_rep, error);
    if (!sh_updated) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(sh_updated);

    // Changed engine shader is refused and names the shader.
    const std::string rt_sh_bad = own_runtime(p::join(dir, "rt-sh-bad"), "linux", player_key_fixture::elf_player(2, 65536));
    JAGE_CHECK(p::create_directories(p::join(rt_sh_bad, "shaders")));
    JAGE_CHECK(p::write_text(p::join(rt_sh_bad, "shaders/common.slang"), shader_src + "// altered\n"));
    JAGE_CHECK(!b::update_build_runtime(sh_build, rt_sh_bad, p::join(dir, "sh-bad"), dev_key, sh_rep, error) &&
               error.find("shaders/common.slang") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(dir, "sh-bad")));

    // A client without shader sources is compared by its pack's list and gets none from the runtime.
    const std::string sh_client = p::join(dir, "sh-client");
    shader_build(sh_client, jage::shaders::slang_version(), jage::assets::kMeshEncoderVersion, false);
    const bool client_updated = b::update_build_runtime(sh_client, rt_sh_ok, p::join(dir, "sh-client-ok"), dev_key, sh_rep, error);
    if (!client_updated) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(client_updated && !p::exists(p::join(dir, "sh-client-ok/shaders/common.slang")));
    JAGE_CHECK(!b::update_build_runtime(sh_client, rt_sh_bad, p::join(dir, "sh-bad"), dev_key, sh_rep, error) && error.find("changes the engine shader shaders/common.slang") != std::string::npos);

    // Another shader compiler, a mesh format this engine does not make, a pack that does not read and a runtime of another engine are refused by name.
    shader_build(p::join(dir, "sh-compiler"), "slang-1", jage::assets::kMeshEncoderVersion);
    JAGE_CHECK(!b::update_build_runtime(p::join(dir, "sh-compiler"), rt_sh_ok, p::join(dir, "sh-bad"), dev_key, sh_rep, error) && error.find("another shader compiler (compiler: slang-1") != std::string::npos);
    shader_build(p::join(dir, "sh-mesh"), jage::shaders::slang_version(), jage::assets::kMeshEncoderVersion - 1);
    JAGE_CHECK(!b::update_build_runtime(p::join(dir, "sh-mesh"), rt_sh_ok, p::join(dir, "sh-bad"), dev_key, sh_rep, error) && error.find("the build's mesh data is of version") != std::string::npos);
    copy_tree(sh_build, p::join(dir, "sh-torn"));
    JAGE_CHECK(p::write_text(p::join(dir, "sh-torn/packs/jage.shaders.jagepack"), "torn"));
    JAGE_CHECK(!b::update_build_runtime(p::join(dir, "sh-torn"), rt_sh_ok, p::join(dir, "sh-bad"), dev_key, sh_rep, error) && error.find("the pack packs/jage.shaders.jagepack of the build cannot be read") != std::string::npos);
    const std::string rt_other = make_standin_runtime(p::join(dir, "rt-other"), "linux", b::engine_version_name(), "other01", base_player);
    JAGE_CHECK(!b::update_build_runtime(sh_build, rt_other, p::join(dir, "sh-bad"), dev_key, sh_rep, error) && error.find("with the jage of the runtime's engine") != std::string::npos);

    // Bug: a server build took the client's player, and nothing kept a server-only library out of a client.
    const std::string rt_sides = own_runtime(p::join(dir, "rt-sides"), "linux", base_player);
    std::string sides_text;
    JAGE_CHECK(p::read_text(p::join(rt_sides, "runtime.json"), sides_text));
    j::Value sides = parse_json(sides_text);
    sides.set("server_player", j::Value("server"));
    const std::vector<std::uint8_t> server_player = player_key_fixture::elf_player(1, 70000);
    JAGE_CHECK(p::create_directories(p::join(rt_sides, "server")) && p::write_text(p::join(rt_sides, "runtime.json"), j::write(sides) + "\n") && p::write_file(p::join(rt_sides, "server/jage-player"), server_player));
    std::vector<std::uint8_t> side_player;
    copy_tree(built, p::join(dir, "server-build"));
    edit_manifest(p::join(dir, "server-build"), [](j::Value& m) { m.find("player")->set("role", j::Value("server")); });
    JAGE_CHECK(b::update_build_runtime(p::join(dir, "server-build"), rt_sides, p::join(dir, "server-out"), dev_key, sh_rep, error));
    JAGE_CHECK(p::read_file(p::join(dir, "server-out/EngineUpdateTest"), side_player) && side_player == server_player && !p::exists(p::join(dir, "server-out/server")));
    JAGE_CHECK(b::update_build_runtime(built, rt_sides, p::join(dir, "client-out"), dev_key, sh_rep, error));
    JAGE_CHECK(p::read_file(p::join(dir, "client-out/EngineUpdateTest"), side_player) && side_player == base_player && !p::exists(p::join(dir, "client-out/server")));
    std::vector<std::uint8_t> marked = base_player;
    for (const char c : std::string_view("JAGE-SERVER-ONLY:rules/anticheat;")) marked.push_back(static_cast<std::uint8_t>(c));
    JAGE_CHECK(p::write_file(p::join(rt_sides, "jage-player"), marked));
    JAGE_CHECK(!b::update_build_runtime(built, rt_sides, p::join(dir, "marked-out"), dev_key, sh_rep, error) && error.find("rules/anticheat") != std::string::npos);

    // 2) A manifest from before "framework" says it through its assemblies or its packed project.json, and one that says neither is refused.
    const std::string rt_fw = own_runtime(p::join(dir, "rt-fw"), "linux", base_player);
    JAGE_CHECK(p::create_directories(p::join(rt_fw, "framework")));
    JAGE_CHECK(p::write_file(p::join(rt_fw, "framework/jage-player"), fw_player));
    // an assembly in the build asks the runtime for the notices of C#
    JAGE_CHECK(p::write_text(p::join(rt_fw, "runtime-notices.json"), R"({"version":1,"platform":"linux","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"},{"name":"Fixture .NET","feature":"csharp","text":"fixture .NET licence\n"}]})"));
    std::vector<std::uint8_t> got_player;
    const auto updated_player = [&](const std::string& from) {
        got_player.clear();
        const std::string out = from + "-out";
        const bool ok = b::update_build_runtime(from, rt_fw, out, dev_key, sh_rep, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok && p::read_file(p::join(out, "EngineUpdateTest"), got_player);
    };
    copy_tree(built, p::join(dir, "fw-asm"));
    edit_manifest(p::join(dir, "fw-asm"), [](j::Value& m) {
        (void)m.erase("framework");
        m.find("player")->set("assemblies", j::Value(j::Array{j::Value("csharp/Jage.Framework.dll")}));
    });
    JAGE_CHECK(updated_player(p::join(dir, "fw-asm")) && got_player == fw_player);
    copy_tree(built, p::join(dir, "fw-none"));
    edit_manifest(p::join(dir, "fw-none"), [](j::Value& m) { (void)m.erase("framework"); });
    JAGE_CHECK(updated_player(p::join(dir, "fw-none")) && got_player == base_player);
    std::string project_text;
    JAGE_CHECK(p::read_text(p::join(project, "project.json"), project_text));
    j::Value with_framework = parse_json(project_text);
    j::Value settings = with_framework.find("settings") != nullptr ? *with_framework.find("settings") : j::Value(j::Object{});
    settings.set("framework", j::Value(true));
    with_framework.set("settings", std::move(settings));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), j::write(with_framework) + "\n"));
    if (!build_into(p::join(dir, "fw-proj"))) return;
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), project_text));
    edit_manifest(p::join(dir, "fw-proj"), [](j::Value& m) { JAGE_CHECK(m.find("framework") != nullptr && m.find("framework")->as_bool() && m.erase("framework")); });
    JAGE_CHECK(updated_player(p::join(dir, "fw-proj")) && got_player == fw_player);
    copy_tree(built, p::join(dir, "fw-unknown"));
    edit_manifest(p::join(dir, "fw-unknown"), [](j::Value& m) {
        (void)m.erase("framework");
        JAGE_CHECK(std::erase_if(m.find("content")->as_array(), [](const j::Value& c) { return c.find("path")->as_string() == "project.json"; }) == 1);
    });
    JAGE_CHECK(!b::update_build_runtime(p::join(dir, "fw-unknown"), rt_fw, p::join(dir, "fw-unknown-out"), dev_key, sh_rep, error) &&
               error.find("framework") != std::string::npos);

    // 3) Non-empty --out is refused without modifying its existing files.
    const std::string nonempty_out = p::join(dir, "nonempty-out");
    JAGE_CHECK(p::create_directories(nonempty_out));
    JAGE_CHECK(p::write_text(p::join(nonempty_out, "keep.txt"), "sentinel\n"));
    JAGE_CHECK(!b::update_build_runtime(sh_build, rt_sh_ok, nonempty_out, dev_key, sh_rep, error) &&
               error.find("not empty") != std::string::npos);
    std::string keep_text;
    JAGE_CHECK(p::read_text(p::join(nonempty_out, "keep.txt"), keep_text) && keep_text == "sentinel\n");

    // 4) An update in place stages beside and swaps; a failure leaves the source untouched with no leftovers. The folder stays the project's, and a
    // build that writes into it at that time refuses the update.
    const std::string inplace_build = p::join(dir, "inplace-build");
    if (!build_into(inplace_build)) return;
    std::string before_m, marker, after_m;
    JAGE_CHECK(p::read_text(p::join(inplace_build, "manifest.json"), before_m) && p::read_text(p::join(inplace_build, ".jage-build"), marker));
    JAGE_CHECK(!b::update_build_runtime(inplace_build, rt_other, "", dev_key, sh_rep, error));
    {
        p::FileLock other_build;
        JAGE_CHECK(other_build.acquire(p::join(inplace_build, ".jage-build.lock")));
        JAGE_CHECK(!b::update_build_runtime(inplace_build, rt_sh_ok, "", dev_key, sh_rep, error) && error.find("another build is writing into " + inplace_build) != std::string::npos);
        JAGE_CHECK(!b::update_build_runtime(inplace_build, rt_sh_ok, p::join(dir, "locked-out"), dev_key, sh_rep, error) && error.find("another build is writing into " + inplace_build) != std::string::npos);
    }
    JAGE_CHECK(p::read_text(p::join(inplace_build, "manifest.json"), after_m) && after_m == before_m);
    // the game's symbols follow to the new build id, the earlier player's do not, and the new player's come with them
    const std::string built_id = parse_json(before_m).find("identity")->find("build")->as_string(), store = p::join(dir, "symbols");
    JAGE_CHECK(p::create_directories(p::join(store, built_id)) && p::write_text(p::join(store, built_id + "/JageGame.so.debug"), "game") && p::write_text(p::join(store, built_id + "/jage-player.debug"), "earlier"));
    JAGE_CHECK(p::create_directories(p::join(rt_sh_ok, "symbols")) && p::write_text(p::join(rt_sh_ok, "symbols/jage-player.pdb"), "new"));
    JAGE_CHECK(b::update_build_runtime(inplace_build, rt_sh_ok, "", dev_key, sh_rep, error) && sh_rep.before_build == built_id && sh_rep.symbols == p::join(store, sh_rep.after_build));
    std::string symbol_text;
    JAGE_CHECK(p::read_text(p::join(sh_rep.symbols, "JageGame.so.debug"), symbol_text) && symbol_text == "game" && p::read_text(p::join(sh_rep.symbols, "jage-player.pdb"), symbol_text) && symbol_text == "new");
    JAGE_CHECK(!p::exists(p::join(sh_rep.symbols, "jage-player.debug")) && p::exists(p::join(store, built_id + "/JageGame.so.debug")));
    copy_tree(built, p::join(dir, "native-game"));
    edit_manifest(p::join(dir, "native-game"), [](j::Value& m) { m.find("player")->set("game", j::Value("game/JageGame.so")); });
    JAGE_CHECK(!b::update_build_runtime(p::join(dir, "native-game"), rt_sh_ok, p::join(dir, "native-out"), dev_key, sh_rep, error, false, p::join(dir, "nowhere")) &&
               error.find("no symbols of build " + built_id.substr(0, 12) + " in " + p::join(dir, "nowhere")) != std::string::npos);
    b::VerifyReport inplace_ver;
    JAGE_CHECK(b::verify_build(inplace_build, dev_key.public_hex(), inplace_ver, error) && inplace_ver.mismatches.empty());
    JAGE_CHECK(p::read_text(p::join(inplace_build, ".jage-build"), after_m) && after_m == marker);
    std::vector<p::FileInfo> top_entries;
    JAGE_CHECK(p::list_directory(dir, top_entries));
    for (const p::FileInfo& e : top_entries) {
        JAGE_CHECK(e.name.find(".jage-rt-stage-") == std::string::npos && e.name.find(".jage-rt-prev-") == std::string::npos);
    }

    // 5) Downgrade and unparseable engine versions are refused.
    copy_tree(built, p::join(dir, "later-build"));
    edit_manifest(p::join(dir, "later-build"), [](j::Value& m) { m.find("identity")->set("engine", j::Value("99.0.0+later")); });
    JAGE_CHECK(!b::update_build_runtime(p::join(dir, "later-build"), rt_sh_ok, p::join(dir, "down-out"), dev_key, sh_rep, error) && error.find("downgrade") != std::string::npos);
    const std::string rt_unparse = make_standin_runtime(p::join(dir, "rt-unparse"), "linux", "not-a-semver", "bad01", base_player);
    JAGE_CHECK(!b::update_build_runtime(inplace_build, rt_unparse, p::join(dir, "unparse-out"), dev_key, sh_rep, error) &&
               error.find("unparseable") != std::string::npos);

    // 6) Runtime folder tampered relative to its own export package index.json is refused before signing.
    const std::string pkg_dir = p::join(dir, "export-pkg");
    const std::string pkg_rt = p::join(pkg_dir, "runtime");
    JAGE_CHECK(p::create_directories(p::join(pkg_rt, "shaders")));
    const std::string pkg_rt_json = "{\"format\":\"jage-runtime\",\"platform\":\"linux\",\"version\":\"" + b::engine_version_name() + "\",\"commit\":\"" + b::engine_commit_name() + "\"}\n";
    JAGE_CHECK(p::write_text(p::join(pkg_rt, "runtime.json"), pkg_rt_json));
    JAGE_CHECK(p::write_file(p::join(pkg_rt, "jage-player"), base_player));
    JAGE_CHECK(p::write_text(p::join(pkg_rt, "shaders/common.slang"), shader_src));
    b::ExportManifest em;
    em.kind = std::string(b::kKindExport);
    em.platform = "linux";
    em.display_name = "Linux";
    em.family = "desktop";
    em.graphics = "none";
    em.engine_version = b::engine_version_name();
    em.engine_commit = b::engine_commit_name();
    em.access = "public";
    em.hosts = {"linux-x86_64"};
    em.files = {
        {"runtime/jage-player", static_cast<std::uint64_t>(base_player.size()), jage::core::sha256(base_player).hex(), "", true},
        {"runtime/runtime.json", static_cast<std::uint64_t>(pkg_rt_json.size()), jage::core::sha256(std::string_view(pkg_rt_json)).hex(), "", false},
        {"runtime/shaders/common.slang", static_cast<std::uint64_t>(shader_src.size()), jage::core::sha256(std::string_view(shader_src)).hex(), "", false}
    };
    JAGE_CHECK(p::write_text(p::join(pkg_dir, "index.json"), b::write_export_manifest(em)));
    // Tamper one byte of jage-player after index.json was written.
    std::vector<std::uint8_t> tampered = base_player;
    tampered[0] ^= 0xffu;
    JAGE_CHECK(p::write_file(p::join(pkg_rt, "jage-player"), tampered));
    JAGE_CHECK(!b::update_build_runtime(inplace_build, pkg_rt, p::join(dir, "tampered-out"), dev_key, sh_rep, error) &&
               error.find("tampered") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(dir, "tampered-out")));
}

JAGE_TEST(engine_update, drawn_runtime_update_renders_frame_and_refuses_changed_shader) {
    namespace pf = package_fixture;
    std::string rt_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_PLAYER_RUNTIME_DIR, "runtime.json"), rt_text));
    const j::Value rt_json = parse_json(rt_text);
    const std::string graphics = rt_json.find("graphics") != nullptr ? rt_json.find("graphics")->as_string() : std::string();
    if (graphics.empty() || graphics == "none") return;
    if (!jage::test::require_native_backend("drawn runtime update")) return;

    const jage::test::TempDir dir_tmp("engine-update-drawn", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_audio_project(p::join(dir, "project"));
    const std::string home = p::join(dir, "home");
    const std::string built = p::join(dir, "built");
    const std::string updated = p::join(dir, "updated");
    JAGE_CHECK(p::create_directories(home));

    const p::ProcessResult build_res = pf::cli({"build", project, "--platform", b::host_platform(), "--out", built, "--runtime", JAGE_PLAYER_RUNTIME_DIR, "--json"}, home_env(home));
    if (build_res.exit_code != 0) std::printf("    drawn build failed (%d): %s\n", build_res.exit_code, (build_res.stdout_text + build_res.stderr_text).substr(0, 1200).c_str());
    JAGE_CHECK(build_res.exit_code == 0);
    const j::Value build_report = parse_json(build_res.stdout_text);
    const std::string built_exe = build_report.find("executable") != nullptr ? build_report.find("executable")->as_string() : std::string();
    JAGE_CHECK(!built_exe.empty() && built_exe.starts_with(built + "/"));

    // 1) Runtime update with unchanged engine shaders succeeds and renders a real frame without shader misses.
    const std::string rt_same = p::join(dir, "rt-same");
    copy_tree(JAGE_PLAYER_RUNTIME_DIR, rt_same);
    JAGE_CHECK(p::write_text(p::join(rt_same, "runtime-patch.dat"), "patched\n"));
    b::RuntimeUpdateReport ok_rep;
    std::string error;
    JAGE_CHECK(b::update_build_runtime(built, rt_same, updated, b::SigningKey::development(), ok_rep, error));
    b::VerifyReport ver;
    JAGE_CHECK(b::verify_build(updated, b::SigningKey::development().public_hex(), ver, error) && ver.mismatches.empty());

    const std::string updated_exe = p::join(updated, built_exe.substr(built.size() + 1));
    const std::string shot = p::join(dir, "updated-frame.png");
    const std::string player_home = p::join(dir, "player-home");
    JAGE_CHECK(p::create_directories(player_home));
    const std::vector<std::string_view> draw_args = {"--no-splash", "--batch-mode", "--fixed-hz", "60", "--size", "320x180", "--frames", "2", "--screenshot", shot};
    p::ProcessResult drawn;
    JAGE_CHECK(p::run_process(p::ProgramClass::ProjectCode, updated_exe, draw_args, drawn, {}, home_env(player_home)));
    if (drawn.exit_code != 0) std::printf("    drawn player exited %d: %s\n", drawn.exit_code, (drawn.stdout_text + drawn.stderr_text).substr(0, 800).c_str());
    JAGE_CHECK(drawn.exit_code == 0);
    JAGE_CHECK((drawn.stdout_text + drawn.stderr_text).find("no precompiled shader for") == std::string::npos);
    std::vector<std::uint8_t> png_bytes;
    jage::assets::Image img;
    JAGE_CHECK(p::read_file(shot, png_bytes) && jage::assets::decode_png(png_bytes, img, error) && img.width == 320 && img.height == 180);

    // 2) Modifying one engine shader in the updated runtime is refused cleanly against the precompiled shader pack.
    const std::string rt_bad = p::join(dir, "rt-changed-shader");
    copy_tree(rt_same, rt_bad);
    std::string target_shader;
    std::vector<p::FileInfo> sh_files;
    JAGE_CHECK(p::list_directory(p::join(rt_bad, "shaders"), sh_files));
    for (const p::FileInfo& f : sh_files) {
        if (!f.directory && f.name.ends_with(".slang")) { target_shader = f.name; break; }
    }
    JAGE_CHECK(!target_shader.empty());
    std::string orig_shader;
    const std::string target_path = p::join(p::join(rt_bad, "shaders"), target_shader);
    JAGE_CHECK(p::read_text(target_path, orig_shader));
    JAGE_CHECK(p::write_text(target_path, orig_shader + "\n// changed engine shader\n"));
    b::RuntimeUpdateReport fail_rep;
    const std::string refused_out = p::join(dir, "refused-drawn");
    JAGE_CHECK(!b::update_build_runtime(built, rt_bad, refused_out, b::SigningKey::development(), fail_rep, error) &&
               error.find("shaders/" + target_shader) != std::string::npos);
    JAGE_CHECK(!p::exists(refused_out));
}
