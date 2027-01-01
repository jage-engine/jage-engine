#pragma once
#include <span>
#include <string>
#include <cstdint>
#include <string_view>

namespace jage::core {

// Engine version and the build profile this binary was built for.
// Deterministic by construction: no build timestamp, no machine name.
struct Version {
    int major;
    int minor;
    int patch;
    std::string_view prerelease;  // "dev" between releases, empty on a release tag
};

// From the git tags at build time (manual 01, "Versions and releases"); out of line, so only version.cpp builds again per commit or tag.
[[nodiscard]] Version version() noexcept;
// "<major>.<minor>.<patch>[-<prerelease>]", SemVer without the commit
[[nodiscard]] std::string_view version_name() noexcept;

enum class Profile { Editor, Game, Server, Host, Bake };

[[nodiscard]] Profile profile() noexcept;
[[nodiscard]] std::string_view profile_name() noexcept;
// "<version_name()>+<commit>"
[[nodiscard]] std::string_view version_string() noexcept;
// The engine's name wherever a person reads it (window titles, About, help, the docs); the command and the identifiers stay jage.
inline constexpr std::string_view kProductName = "JAGE Engine";
inline constexpr std::string_view kMaker = "\xC2\xA9 2026-2027 SilentFuture";  // on the start window and in About
// "<kProductName> <version_string()>": the engine mark a game's binary carries (manual 28, "The engine mark")
[[nodiscard]] std::string_view engine_mark() noexcept;
// Default product version when a project omits settings.player.version: shared by Application.Version, build manifests and packagers.
inline constexpr std::string_view kDefaultProductVersion = "1.0";
// "unknown" outside a checkout of the engine's own
[[nodiscard]] std::string_view build_commit() noexcept;
// Number of commits reachable from the engine's commit (0 outside a non-shallow checkout).
[[nodiscard]] std::uint64_t build_revision() noexcept;
// the CMake configuration ("RelWithDebInfo", "Debug") and the sanitizer ("address", "thread", "" without one) this binary was built with
[[nodiscard]] std::string_view build_type() noexcept;
[[nodiscard]] std::string_view build_sanitizer() noexcept;
// The floating-point configuration of relaxed code (compiler, its version, architecture, build type, class): what a relaxed derivation key carries (manual 10)
[[nodiscard]] std::string_view fp_config_id() noexcept;

struct ModuleIdentity {
    std::string_view name;
    std::string_view version;
    std::string_view commit;  // abbreviated commit, "unknown" outside a checkout
    bool network_types = false;  // jage_module(... NETWORK_TYPES): its native types may change the protocol version (manual 27)
    bool client = true, server = true;  // the player of a client, of a server holds a part of it
};
struct ModuleRegistration { explicit ModuleRegistration(const ModuleIdentity& m) noexcept; };
[[nodiscard]] std::span<const ModuleIdentity> modules() noexcept;  // sorted by name
// Two modules of one name with different versions or commits in this binary: what a start says, empty when none.
[[nodiscard]] std::string module_conflict();
// The engine's name in folders, packages and pins: the commit, with modules "<commit>-m<12 hex>" of their names, versions and commits (manual 01, "Modules").
[[nodiscard]] std::string engine_key();
[[nodiscard]] std::string engine_key(std::string_view commit, std::span<const ModuleIdentity> modules);

// A library of SERVER_LIBRARIES in this binary, by the mark `jage build` looks for in a client (manual 28, "Server code never ships in a client").
struct ServerOnlyLibrary { explicit ServerOnlyLibrary(std::string_view mark) noexcept; };
[[nodiscard]] std::span<const std::string_view> server_only_libraries() noexcept;

// The built game this process runs, from its signed manifest (manual 28, "The game's identity"): the build's own id (the manifest's hash),
// its content id and the game's code id (player.code, the same for every role and platform built from one tree). Empty strings otherwise.
struct GameIdentity {
    std::string build;
    std::string content;
    std::string code;
};
void set_game_identity(GameIdentity identity);
[[nodiscard]] GameIdentity game_identity();

[[nodiscard]] std::string_view build_platform() noexcept;
[[nodiscard]] std::string_view build_compiler() noexcept;
// What `jage version` prints, without the last line's end: the engine and its profile, the build, then one line for each module.
[[nodiscard]] std::string version_lines();

}  // namespace jage::core
