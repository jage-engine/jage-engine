// build::rebase_game_code on two signed layouts written by hand: what the rewrite keeps of the manifest's player object.
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
constexpr const char* kCode = "1a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f708192a3b4c5d6e7f809";

// a signed layout whose code is one game library of these bytes
jage::test::TempDir layout(const std::string& tag, const std::vector<std::uint8_t>& library, const char* code, const std::string& game = "game/JageGame.dylib") {
    jage::test::TempDir dir_tmp_1("rebase", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "game")) && p::write_file(p::join(dir, game), library));
    const j::Value m(j::Object{{"format", j::Value("jage-build")}, {"version", j::Value(b::kManifestVersion)},
                               {"identity", j::Value(j::Object{{"build", j::Value(tag)}, {"code", j::Value("")}})},
                               {"player", j::Value(j::Object{{"game", j::Value(game)}, {"game_patch", j::Value("")}, {"game_hash", j::Value("")}, {"code", j::Value(code)}})},
                               {"files", j::Value(j::Array{j::Value(j::Object{{"path", j::Value(game)}, {"class", j::Value("code")},
                                                                               {"size", j::Value(static_cast<std::uint64_t>(library.size()))}, {"hash", j::Value(jage::core::sha256(library).hex())}})})}});
    const std::string text = j::write(m) + "\n";
    const b::SigningKey key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(dir, "manifest.json"), text) &&
               p::write_text(p::join(dir, "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    return dir_tmp_1;
}
}  // namespace

// The rebase rewrites game_patch and game_hash alone: player.code stays the new build's own (manual 28, "player.code").
JAGE_TEST(rebase, the_manifest_code_survives_a_rebase) {
    const std::vector<std::uint8_t> old_library(4096, 7);
    std::vector<std::uint8_t> new_library = old_library;
    new_library[100] = 9;
    const jage::test::TempDir base_dir = layout("base", old_library, "90a1b2c3d4e5f6071a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f7080");
    const std::string& base = base_dir.path();
    const jage::test::TempDir next_dir = layout("next", new_library, kCode);
    const std::string& next = next_dir.path();
    std::string id, error;
    JAGE_CHECK(b::rebase_game_code(next, base, b::SigningKey::development(), id, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::string text;
    j::Value m;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(next, "manifest.json"), text) && j::parse(text, m, perr));
    const j::Value* player = m.find("player");
    JAGE_CHECK(player != nullptr && player->find("game_patch") != nullptr && !player->find("game_patch")->as_string().empty());
    JAGE_CHECK(player != nullptr && player->find("code") != nullptr && player->find("code")->as_string() == kCode);
    (void)p::remove_directory(base);
    (void)p::remove_directory(next);
}

JAGE_TEST(rebase, a_code_base_with_another_library_name_is_refused) {
    const std::vector<std::uint8_t> library(4096, 7);
    const jage::test::TempDir next = layout("next", library, kCode), other = layout("other", library, kCode, "game/Other.dylib");
    std::string id, error;
    JAGE_CHECK(!b::rebase_game_code(next.path(), other.path(), b::SigningKey::development(), id, error) && error.find("ships no game/JageGame.dylib") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(next.path(), "game/JageGame.dylib.patch")));
}
