#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The engine mark of a built game: name and version of the engine where the platform's own tools read them (manual 28, "The engine mark").
namespace jage::build {

struct EngineMark {
    std::string file;     // below the folder, "<package>/<entry>" inside a package
    std::string engine;   // "JAGE Engine"
    std::string version;  // "<version>+<commit>"
};
// What `jage build info` prints: the identity of the signed manifest, empty members without one, and every mark found.
struct GameInfo {
    std::string product, version, platform, profile, build, engine;
    std::vector<EngineMark> marks;
    std::string release_key;  // the public key its player holds of its own; empty: it trusts the key of its engine
};
// A build's --out folder, its layout, its bundle or its package (.apk, .aab, .ipa). False without a manifest and without a mark.
[[nodiscard]] bool read_game_info(std::string_view path, GameInfo& out, std::string& error);

// The mark of one file's bytes: an ELF note, a Mach-O section, a Windows version resource or an Info.plist. Untrusted bytes; false without one.
[[nodiscard]] bool read_engine_mark(std::span<const std::uint8_t> bytes, EngineMark& out);

// Writes the game's name into the FileDescription of a Windows player, which has room for 127 UTF-16 units; a longer name is cut. False without that resource.
[[nodiscard]] bool name_program(std::span<std::uint8_t> program, std::string_view name);

}  // namespace jage::build
