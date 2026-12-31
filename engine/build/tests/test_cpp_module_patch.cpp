// One-line C++ game module patch verification: shipping code layout, 20 MB Steam cap, estimator input and pack guard (manual 28).
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "listed_build.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/macos_seal.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

j::Value parse_json(std::string_view text) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    return v;
}

std::vector<std::uint8_t> noise_png(std::uint32_t seed, std::uint32_t size = 64) {
    jage::assets::Image img;
    img.width = img.height = size;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4u);
    std::uint32_t x = seed * 2654435761u + 1u;
    for (std::uint8_t& px : img.pixels) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        px = static_cast<std::uint8_t>(x);
    }
    return jage::assets::encode_png(img);
}

std::string make_runtime(const std::string& root) {
    JAGE_CHECK(p::create_directories(root));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"),
                             "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"version\": \"" + b::engine_version_name() + "\"}\n"));
    const std::vector<std::uint8_t> exe(2u * b::kMiB + 97u, 0x5Au);
    JAGE_CHECK(p::write_file(p::join(root, "jage-player"), exe));
    return root;
}

std::string make_cpp_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "CppPatchTest", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")) && p::create_directories(p::join(root, "assets/art")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/a.png"), noise_png(11)));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/b.png"), noise_png(22)));
    JAGE_CHECK(p::write_text(p::join(root, "assets/art/crate.material.json"), R"({"shader": "Lit", "textures": {"_BaseMap": "ui/a.png"}})"));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    return root;
}

b::BuildResult build_with_module(const std::string& project, const std::string& runtime, const std::string& out, const std::string& module_path, const std::string& code_base = {}) {
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    o.modules = {module_path};
    o.code_base = code_base;
    b::BuildResult r;
    std::string error;
    const bool ok = b::testing::listed_build(o, r, error);
    if (!ok) std::printf("    build failed: %s\n", error.c_str());
    JAGE_CHECK(ok);
    return r;
}

b::PatchReport estimate_steam(const std::string& base, const std::string& next) {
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

std::vector<std::string> listed_paths(const std::string& out, std::vector<std::string> rels) {
    const std::string l = b::layout_directory(out);
    if (l.size() > out.size()) {
        const std::string prefix = l.substr(out.size() + 1);
        const std::string app = prefix.substr(0, prefix.size() - std::string_view("/Contents/Resources").size());
        for (std::string& f : rels) f = prefix + "/" + f;
        rels.push_back(app + "/Contents/Info.plist");
    }
    std::sort(rels.begin(), rels.end());
    return rels;
}

// Signed desktop layout with one C++ module and one content pack for controlled size and refusal tests.
// The identities of the file classes, which the player and verify_build compare with the files listed.
void name_classes(j::Value& manifest) {
    for (const char* cls : {"runtime", "code", "content"}) {
        jage::core::Sha256Stream hash;
        for (const j::Value& f : manifest.find("files")->as_array())
            if (f.find("class")->as_string() == cls) hash.update(f.find("path")->as_string() + "\t" + f.find("hash")->as_string() + "\n");
        manifest.find("identity")->set(cls, j::Value(hash.finish().hex()));
    }
}

void write_signed_module_layout(const std::string& dir, const std::string& mod_rel, const std::vector<std::uint8_t>& mod_bytes, const std::vector<std::uint8_t>& pack_bytes, const std::vector<std::uint8_t>& exe_bytes, bool knows_module_diffs = true) {
    JAGE_CHECK(p::create_directories(p::join(dir, "modules")) && p::create_directories(p::join(dir, "packs")));
    JAGE_CHECK(p::write_file(p::join(dir, mod_rel), mod_bytes));
    JAGE_CHECK(p::write_file(p::join(dir, "packs/main.jagepack"), pack_bytes));
    JAGE_CHECK(p::write_file(p::join(dir, "jage-player"), exe_bytes));
    j::Value m(j::Object{
        {"format", j::Value("jage-build")},
        {"version", j::Value(b::kManifestVersion)},
        {"chunk", j::Value(b::kMiB)},
        {"identity", j::Value(j::Object{{"platform", j::Value(b::host_platform())}, {"build", j::Value(jage::core::sha256(mod_bytes).hex())}, {"code", j::Value("")}})},
        {"player", j::Value(j::Object{{"project", j::Value("content")}, {"assemblies", j::Value(j::Array{})}, {"modules", j::Value(j::Array{j::Value(mod_rel)})}, {"game", j::Value("")}, {"game_patch", j::Value("")}, {"game_hash", j::Value("")}, {"code", j::Value("")}})},
        {"files", j::Value(j::Array{
            j::Value(j::Object{{"path", j::Value("jage-player")}, {"class", j::Value("runtime")}, {"size", j::Value(static_cast<std::uint64_t>(exe_bytes.size()))}, {"hash", j::Value(jage::core::sha256(exe_bytes).hex())}}),
            j::Value(j::Object{{"path", j::Value(mod_rel)}, {"class", j::Value("code")}, {"size", j::Value(static_cast<std::uint64_t>(mod_bytes.size()))}, {"hash", j::Value(jage::core::sha256(mod_bytes).hex())}}),
            j::Value(j::Object{{"path", j::Value("packs/main.jagepack")}, {"class", j::Value("content")}, {"size", j::Value(static_cast<std::uint64_t>(pack_bytes.size()))}, {"hash", j::Value(jage::core::sha256(pack_bytes).hex())}}),
        })},
        {"packs", j::Value(j::Array{})},
        {"content", j::Value(j::Array{})},
    });
    if (knows_module_diffs) m.find("player")->set("module_patches", j::Value(j::Array{}));
    name_classes(m);
    const std::string text = j::write(m) + "\n";
    const b::SigningKey key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(dir, "manifest.json"), text));
    JAGE_CHECK(p::write_text(p::join(dir, "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "player.json"), "{\"manifest\": \"manifest.json\"}\n"));
}

}  // namespace

JAGE_TEST(cpp_module_patch, a_development_module_needs_a_development_build) {
    const jage::test::TempDir tmp("development-module");
    b::BuildOptions o;
    o.project = make_cpp_project(tmp.child("project"));
    o.runtime = make_runtime(tmp.child("runtime"));
    o.out = tmp.child("shipping");
    o.platform = b::host_platform();
    o.modules = {JAGE_TEST_REVIEW_MODULE};
    b::BuildResult result;
    std::string error;
    JAGE_CHECK(!b::testing::listed_build(o, result, error));
    JAGE_CHECK(error.find("jage_review_module") != std::string::npos && error.find("--development") != std::string::npos);
    o.development = true;
    o.out = tmp.child("development");
    error.clear();
    JAGE_CHECK(b::testing::listed_build(o, result, error));
}

// Controlled C++ module fixture before and after one changed C++ line in the shipping layout and with code-base rebasing.
JAGE_TEST(cpp_module_patch, one_line_cpp_module_change_stays_under_20_mb_and_records_input_and_files) {
    std::vector<std::uint8_t> base_mod_bytes, patch_mod_bytes;
    JAGE_CHECK(p::read_file(JAGE_TEST_GAMEPLAY_MODULE, base_mod_bytes));
    JAGE_CHECK(p::read_file(JAGE_TEST_GAMEPLAY_MODULE_PATCH, patch_mod_bytes));
    JAGE_CHECK(!base_mod_bytes.empty() && !patch_mod_bytes.empty() && base_mod_bytes != patch_mod_bytes);
    const std::string mod_name(p::file_name(JAGE_TEST_GAMEPLAY_MODULE));
    JAGE_CHECK(mod_name == std::string(p::file_name(JAGE_TEST_GAMEPLAY_MODULE_PATCH)));
    const std::string mod_rel = "modules/" + mod_name;

    const jage::test::TempDir tmp("cpp-module-patch");
    const std::string& dir = tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_cpp_project(p::join(dir, "project"));
    const std::string file = p::join(project, "project.json");
    std::string json;
    j::Value data;
    j::ParseError at;
    JAGE_CHECK(p::read_text(file, json) && j::parse(json, data, at));
    if (!data.find("settings")) data.set("settings", j::Value(j::Object{}));
    data.find("settings")->set("player", j::Value(j::Object{{"annotate_clip_seconds", j::Value(15)}, {"annotate_clip_width", j::Value(640)}}));
    JAGE_CHECK(p::write_text(file, j::write(data)));
    const std::string v1 = p::join(dir, "v1");
    const std::string v2 = p::join(dir, "v2");
    const std::string v2_rebased = p::join(dir, "v2-rebased");

    const b::BuildResult r1 = build_with_module(project, runtime, v1, JAGE_TEST_GAMEPLAY_MODULE);
    JAGE_CHECK(std::count_if(r1.warnings.begin(), r1.warnings.end(), [](const auto& warning) {
        return warning.contains("annotate_clip") && warning.contains("--development");
    }) == 1);
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(b::layout_directory(v1), "manifest.json"), manifest));
    JAGE_CHECK(!manifest.contains("project_commit") && !manifest.contains("project_dirty"));
    const b::BuildResult r2 = build_with_module(project, runtime, v2, JAGE_TEST_GAMEPLAY_MODULE_PATCH);
    JAGE_CHECK(!r1.build_id.empty() && !r2.build_id.empty() && r1.build_id != r2.build_id);

    const b::PatchReport direct = estimate_steam(v1, v2);
    JAGE_CHECK(direct.input.chunk == b::kMiB);
    JAGE_CHECK(direct.input.base_build_id == r1.build_id && direct.input.next_build_id == r2.build_id);
    JAGE_CHECK(direct.input.platform == b::host_platform());
    JAGE_CHECK(direct.input.steam_rules && direct.input.any_offset && direct.input.next_from_folder);
    JAGE_CHECK(direct.input.base_files > 0 && direct.input.next_files == direct.input.base_files);
    JAGE_CHECK(direct.download > 0 && direct.download < b::PatchReport::kCodeModulePatchBudget);
    JAGE_CHECK(direct.code > 0 && direct.content == 0 && direct.runtime == 0);
    JAGE_CHECK(direct.changed_packages.empty() && direct.shifted.empty());
    for (const b::PackDelta& pk : direct.packs)
        JAGE_CHECK(pk.download == 0 && pk.changed_packages == 0 && pk.shifted_packages == 0);
    JAGE_CHECK(direct.within_budget);
    JAGE_CHECK(std::any_of(direct.budgets.begin(), direct.budgets.end(), [](const b::Budget& x) { return x.name == "code-only" && x.applies; }));
    std::string reason;
    JAGE_CHECK(direct.code_only_ok(b::PatchReport::kCodeModulePatchBudget, &reason) && reason.empty());
    JAGE_CHECK(delta_files(direct) == listed_paths(v2, {mod_rel, "manifest.json", "manifest.sig"}));

    const j::Value report_json = direct.json();
    const j::Value* input = report_json.find("input");
    JAGE_CHECK(input != nullptr && input->find("base_build_id") != nullptr && input->find("base_build_id")->as_string() == r1.build_id);
    JAGE_CHECK(input != nullptr && input->find("next_build_id") != nullptr && input->find("next_build_id")->as_string() == r2.build_id);
    JAGE_CHECK(input != nullptr && input->find("chunk") != nullptr && input->find("chunk")->as_int() == static_cast<std::int64_t>(b::kMiB));
    JAGE_CHECK(report_json.find("code_only_ok") != nullptr && report_json.find("code_only_ok")->as_bool());
    const std::string text_summary = direct.text();
    JAGE_CHECK(text_summary.find("input: base " + r1.build_id.substr(0, 12)) != std::string::npos);
    JAGE_CHECK(text_summary.find(mod_rel) != std::string::npos);

    // Apply the shipping code-base diff layout via --code-base and verify byte-identical base module plus small .patch diff.
    const b::BuildResult r2_diff = build_with_module(project, runtime, v2_rebased, JAGE_TEST_GAMEPLAY_MODULE_PATCH, v1);
    JAGE_CHECK(r2_diff.module_patches.size() == 1);
    const std::string rebased_layout = b::layout_directory(v2_rebased);
    std::vector<std::uint8_t> kept_mod, patch_bytes;
    JAGE_CHECK(p::read_file(p::join(rebased_layout, mod_rel), kept_mod) && kept_mod == base_mod_bytes);
    JAGE_CHECK(p::read_file(p::join(rebased_layout, mod_rel + ".patch"), patch_bytes) && !patch_bytes.empty() && patch_bytes.size() < patch_mod_bytes.size());

    const b::PatchReport rebased = estimate_steam(v1, v2_rebased);
    JAGE_CHECK(rebased.code_only_ok(b::PatchReport::kCodeModulePatchBudget, &reason) && reason.empty());
    JAGE_CHECK(rebased.code > 0 && rebased.code < patch_mod_bytes.size() && rebased.download < b::PatchReport::kCodeModulePatchBudget);
    JAGE_CHECK(rebased.content == 0 && rebased.runtime == 0 && rebased.changed_packages.empty() && rebased.shifted.empty());
    JAGE_CHECK(delta_files(rebased) == listed_paths(v2_rebased, {mod_rel + ".patch", "manifest.json", "manifest.sig"}));

    // Opening the rebased build rebuilds and verifies the patched C++ module byte for byte.
    {
        b::Content content;
        b::GameSetup setup;
        std::string open_err;
        JAGE_CHECK(content.open_game(v2_rebased, b::trusted_manifest_key(), p::join(dir, "state"), setup, open_err));
        if (!open_err.empty()) std::printf("    open_game error: %s\n", open_err.c_str());
        JAGE_CHECK(setup.modules.size() == 1);
        std::vector<std::uint8_t> verified_mod;
        JAGE_CHECK(p::read_file(setup.modules[0], verified_mod) && verified_mod == patch_mod_bytes);
    }

    // Re-rebasing an already rebased C++ build against the same code base keeps the exact rebuilt module.
    std::string again_id, again_err;
    JAGE_CHECK(b::rebase_game_code(v2_rebased, v1, b::SigningKey::development(), again_id, again_err));
    {
        b::Content content;
        b::GameSetup setup;
        std::string open_err;
        JAGE_CHECK(content.open_game(v2_rebased, b::trusted_manifest_key(), p::join(dir, "state-again"), setup, open_err));
        std::vector<std::uint8_t> verified_mod;
        JAGE_CHECK(setup.modules.size() == 1 && p::read_file(setup.modules[0], verified_mod) && verified_mod == patch_mod_bytes);
    }

    std::printf("    cpp module %s: whole %zu B, direct download %" PRIu64 " B (code %" PRIu64 " B), code-base diff %zu B (code %" PRIu64 " B, total %" PRIu64 " B)\n",
                mod_name.c_str(), patch_mod_bytes.size(), direct.download, direct.code, patch_bytes.size(), rebased.code, rebased.download);
}

// Guard against unrelated pack changes, >20 MB un-rebased module changes, runtime changes, and tampered module diffs.
JAGE_TEST(cpp_module_patch, unrelated_pack_change_and_oversized_module_fail_the_code_only_guard) {
    const jage::test::TempDir tmp("cpp-module-guard");
    const std::string& dir = tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_cpp_project(p::join(dir, "project"));
    const std::string v1 = p::join(dir, "v1");
    const std::string v2_dirty = p::join(dir, "v2-dirty");

    (void)build_with_module(project, runtime, v1, JAGE_TEST_GAMEPLAY_MODULE);
    JAGE_CHECK(p::write_file(p::join(project, "assets/ui/b.png"), noise_png(99)));
    (void)build_with_module(project, runtime, v2_dirty, JAGE_TEST_GAMEPLAY_MODULE_PATCH);

    const b::PatchReport dirty = estimate_steam(v1, v2_dirty);
    std::string reason;
    JAGE_CHECK(dirty.content > 0 && dirty.changed_packages == std::vector<std::string>{"assets/ui/b.png"});
    JAGE_CHECK(!dirty.code_only_ok(b::PatchReport::kCodeModulePatchBudget, &reason));
    JAGE_CHECK(reason.find("unrelated content or pack changes") != std::string::npos && reason.find("packs/ui.jagepack") != std::string::npos);

    // A 22 MiB C++ module whose 1-line string shift moves every chunk exceeds 20 MB un-rebased and drops below 20 MB after code-base rebasing.
    const std::string big_base = p::join(dir, "big-base");
    const std::string big_next = p::join(dir, "big-next");
    std::vector<std::uint8_t> big_v1(22u * b::kMiB);
    std::uint32_t rng = 0x12345678u;
    for (std::uint8_t& byte : big_v1) {
        rng = rng * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(rng >> 24);
    }
    std::vector<std::uint8_t> big_v2 = big_v1;
    for (std::size_t off = 128; off < big_v2.size(); off += b::kMiB) big_v2[off] ^= 0x5Au;
    const std::vector<std::uint8_t> pack(16384u, 0x33u);
    const std::vector<std::uint8_t> exe(65536u, 0x77u);
    write_signed_module_layout(big_base, "modules/liblarge.so", big_v1, pack, exe);
    write_signed_module_layout(big_next, "modules/liblarge.so", big_v2, pack, exe);

    const b::PatchReport oversized = estimate_steam(big_base, big_next);
    JAGE_CHECK(oversized.download > b::PatchReport::kCodeModulePatchBudget && oversized.content == 0 && oversized.runtime == 0);
    JAGE_CHECK(!oversized.code_only_ok(b::PatchReport::kCodeModulePatchBudget, &reason));
    JAGE_CHECK(reason.find("exceeds code-only cap 20000000 bytes") != std::string::npos);

    std::string rebased_id, err;
    JAGE_CHECK(b::rebase_game_code(big_next, big_base, b::SigningKey::development(), rebased_id, err));
    const b::PatchReport after_rebase = estimate_steam(big_base, big_next);
    JAGE_CHECK(after_rebase.code_only_ok(b::PatchReport::kCodeModulePatchBudget, &reason) && reason.empty());
    JAGE_CHECK(after_rebase.download < 1000 * 1000 && after_rebase.content == 0 && after_rebase.runtime == 0);
    {
        b::Content content;
        b::GameSetup setup;
        std::string open_err;
        JAGE_CHECK(content.open_game(big_next, b::trusted_manifest_key(), p::join(dir, "state-big"), setup, open_err));
        std::vector<std::uint8_t> verified_mod;
        JAGE_CHECK(setup.modules.size() == 1 && p::read_file(setup.modules[0], verified_mod) && verified_mod == big_v2);
    }

    // Unrelated runtime change is refused by code_only_ok.
    const std::string rt_next = p::join(dir, "rt-next");
    std::vector<std::uint8_t> exe2 = exe;
    exe2[0] ^= 0xFFu;
    write_signed_module_layout(rt_next, "modules/liblarge.so", big_v1, pack, exe2);
    const b::PatchReport rt_rep = estimate_steam(big_base, rt_next);
    JAGE_CHECK(rt_rep.runtime > 0 && !rt_rep.code_only_ok(b::PatchReport::kCodeModulePatchBudget, &reason));
    JAGE_CHECK(reason.find("unrelated runtime delta") != std::string::npos);

    // Rebasing onto a base that ships no matching module is refused cleanly.
    const std::string other_base = p::join(dir, "other-base");
    write_signed_module_layout(other_base, "modules/libother.so", std::vector<std::uint8_t>(4096u, 1u), pack, exe);
    JAGE_CHECK(!b::rebase_game_code(big_next, other_base, b::SigningKey::development(), rebased_id, err));
    JAGE_CHECK(err.find("as a diff against another code base") != std::string::npos);
    write_signed_module_layout(p::join(dir, "whole-next"), "modules/liblarge.so", big_v2, pack, exe);
    JAGE_CHECK(!b::rebase_game_code(p::join(dir, "whole-next"), other_base, b::SigningKey::development(), rebased_id, err));
    JAGE_CHECK(err.find("ships no module of this build") != std::string::npos);

    // Bug: a build whose player rebuilds no module from a diff became one that loads the code base's old module without a word.
    const std::string old_player = p::join(dir, "old-player");
    write_signed_module_layout(old_player, "modules/liblarge.so", big_v2, pack, exe, false);
    std::vector<std::uint8_t> whole;
    JAGE_CHECK(!b::rebase_game_code(old_player, big_base, b::SigningKey::development(), rebased_id, err) && err.find("rebuilds no C++ module from a diff") != std::string::npos);
    JAGE_CHECK(p::read_file(p::join(old_player, "modules/liblarge.so"), whole) && whole == big_v2);

    // Bug: a later module the code base's folder lacked left the earlier ones replaced under the old signed manifest, and the build no longer started.
    const auto add_module = [&](const std::string& folder, const std::string& rel, const std::vector<std::uint8_t>& bytes) {
        std::string text;
        JAGE_CHECK(p::read_text(p::join(folder, "manifest.json"), text) && p::write_file(p::join(folder, rel), bytes));
        j::Value m = parse_json(text);
        m.find("player")->find("modules")->as_array().emplace_back(rel);
        m.find("files")->as_array().emplace_back(j::Object{{"path", j::Value(rel)}, {"class", j::Value("code")}, {"size", j::Value(static_cast<std::uint64_t>(bytes.size()))}, {"hash", j::Value(jage::core::sha256(bytes).hex())}});
        name_classes(m);
        text = j::write(m) + "\n";
        JAGE_CHECK(p::write_text(p::join(folder, "manifest.json"), text) &&
                   p::write_text(p::join(folder, "manifest.sig"), b::SigningKey::development().sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    };
    const std::string two_base = p::join(dir, "two-base"), two_next = p::join(dir, "two-next");
    const std::vector<std::uint8_t> small_v1(8192u, 3u), small_v2(8192u, 4u);
    write_signed_module_layout(two_base, "modules/liba.so", small_v1, pack, exe);
    add_module(two_base, "modules/libb.so", small_v1);
    write_signed_module_layout(two_next, "modules/liba.so", small_v2, pack, exe);
    add_module(two_next, "modules/libb.so", small_v2);
    JAGE_CHECK(p::remove_file(p::join(two_base, "modules/libb.so")));
    JAGE_CHECK(!b::rebase_game_code(two_next, two_base, b::SigningKey::development(), rebased_id, err) && err.find("two-base/modules/libb.so") != std::string::npos);
    b::VerifyReport untouched;
    JAGE_CHECK(p::read_file(p::join(two_next, "modules/liba.so"), whole) && whole == small_v2 && !p::exists(p::join(two_next, "modules/liba.so.patch")));
    JAGE_CHECK(b::verify_build(two_next, b::SigningKey::development().public_hex(), untouched, err) && untouched.mismatches.empty());

    // Tampering with a rebased module's patch hash in a signed manifest is refused by Content::open_game.
    std::string mtext;
    JAGE_CHECK(p::read_text(p::join(big_next, "manifest.json"), mtext));
    j::Value bad_m = parse_json(mtext);
    bad_m.find("player")->find("module_patches")->as_array()[0].set("hash", j::Value(std::string(64, '0')));
    const std::string bad_text = j::write(bad_m) + "\n";
    const b::SigningKey dev_key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(big_next, "manifest.json"), bad_text));
    JAGE_CHECK(p::write_text(p::join(big_next, "manifest.sig"), dev_key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(bad_text.data()), bad_text.size())) + "\n"));
    {
        b::Content content;
        b::GameSetup setup;
        std::string open_err;
        JAGE_CHECK(!content.open_game(big_next, b::trusted_manifest_key(), p::join(dir, "state-bad"), setup, open_err));
        JAGE_CHECK(open_err.find("does not rebuild from") != std::string::npos);
    }

    // macOS finished_entitlements enables library validation bypass for rebased C++ modules unless overridden.
    const std::string app = p::join(dir, "Sample.app");
    JAGE_CHECK(p::create_directories(p::join(app, "Contents/Resources")));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"),
                             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Sample</string></dict></plist>\n"));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/manifest.json"),
                             R"({"files":[],"player":{"modules":["modules/libgame.dylib"],"module_patches":[{"module":"modules/libgame.dylib","patch":"modules/libgame.dylib.patch","hash":"0000"}]}})"));
    std::vector<std::pair<std::string, bool>> ent_keys;
    JAGE_CHECK(b::macos::finished_entitlements(app, ent_keys, err));
    JAGE_CHECK(std::any_of(ent_keys.begin(), ent_keys.end(), [](const auto& kv) {
        return kv.first == "com.apple.security.cs.disable-library-validation" && kv.second;
    }));
}
