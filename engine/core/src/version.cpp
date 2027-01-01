#include "jage/core/version.hpp"

#include "jage/core/platform_descriptor.hpp"
#include "jage/core/sha256.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if !defined(JAGE_BUILD_COMMIT) || !defined(JAGE_BUILD_TYPE) || !defined(JAGE_BUILD_SANITIZER)
#error "JAGE_BUILD_COMMIT, JAGE_BUILD_TYPE and JAGE_BUILD_SANITIZER must be defined by the build (cmake/JageVersion.cmake, engine/core/CMakeLists.txt)"
#endif
#if !defined(JAGE_VERSION_MAJOR) || !defined(JAGE_VERSION_MINOR) || !defined(JAGE_VERSION_PATCH) || !defined(JAGE_VERSION_PRERELEASE) || !defined(JAGE_VERSION_NAME)
#error "JAGE_VERSION_MAJOR, _MINOR, _PATCH, _PRERELEASE and _NAME must be defined by the build (cmake/JageVersion.cmake, engine/core/CMakeLists.txt)"
#endif

namespace jage::core {

Profile profile() noexcept {
#if defined(JAGE_PROFILE_editor)
    return Profile::Editor;
#elif defined(JAGE_PROFILE_game)
    return Profile::Game;
#elif defined(JAGE_PROFILE_server)
    return Profile::Server;
#elif defined(JAGE_PROFILE_host)
    return Profile::Host;
#elif defined(JAGE_PROFILE_bake)
    return Profile::Bake;
#else
#error "JAGE_PROFILE_<name> must be defined by the build (cmake/JageOptions.cmake)"
#endif
}

std::string_view profile_name() noexcept { return JAGE_PROFILE_NAME; }

Version version() noexcept { return Version{JAGE_VERSION_MAJOR, JAGE_VERSION_MINOR, JAGE_VERSION_PATCH, JAGE_VERSION_PRERELEASE}; }

std::string_view version_name() noexcept { return JAGE_VERSION_NAME; }

std::string_view version_string() noexcept { return JAGE_VERSION_NAME "+" JAGE_BUILD_COMMIT; }

std::string version_lines() {
    const auto text = [](std::initializer_list<std::string_view> parts) {
        std::string out;
        for (const std::string_view p : parts) out += p;
        return out;
    };
    std::string out = text({kProductName, " ", version_string(), " (", profile_name(), " profile)\nbuild ", build_platform(), " ", build_compiler()});
    for (const ModuleIdentity& m : modules()) out += text({"\nmodule ", m.name, " ", m.version, "+", m.commit});
    return out;
}

#define JAGE_ENGINE_MARK "JAGE Engine " JAGE_VERSION_NAME "+" JAGE_BUILD_COMMIT
static_assert(std::string_view(JAGE_ENGINE_MARK).starts_with(kProductName));

namespace {
#if defined(__ELF__)
// an ELF note (readelf -n) of owner JAGE and type 1; the linker keeps notes
struct MarkNote {
    std::uint32_t name_size, text_size, type;
    char name[8];
    char text[(sizeof JAGE_ENGINE_MARK + 3) / 4 * 4];
};
alignas(4)
#if defined(__clang__)
__attribute__((no_sanitize("address")))
#endif
constexpr MarkNote kMark [[gnu::used, gnu::section(".note.jage")]] = {5, sizeof JAGE_ENGINE_MARK, 1, "JAGE", JAGE_ENGINE_MARK};
#elif defined(__APPLE__)
constexpr char kMark [[gnu::used, gnu::section("__TEXT,__jage_mark")]][] = JAGE_ENGINE_MARK;
#endif
}  // namespace

std::string_view engine_mark() noexcept { return JAGE_ENGINE_MARK; }

std::string_view build_commit() noexcept { return JAGE_BUILD_COMMIT; }

std::uint64_t build_revision() noexcept { return static_cast<std::uint64_t>(JAGE_ENGINE_REVISION); }

std::string_view build_type() noexcept { return JAGE_BUILD_TYPE; }

std::string_view build_sanitizer() noexcept { return JAGE_BUILD_SANITIZER; }

namespace {
struct IdentityState {
    std::mutex mutex;
    GameIdentity identity;
};
IdentityState& identity_state() {
    static IdentityState* s = new IdentityState();
    return *s;
}
}  // namespace

void set_game_identity(GameIdentity identity) {
    IdentityState& s = identity_state();
    const std::lock_guard lock(s.mutex);
    s.identity = std::move(identity);
}

GameIdentity game_identity() {
    IdentityState& s = identity_state();
    const std::lock_guard lock(s.mutex);
    return s.identity;
}

namespace {
std::vector<ModuleIdentity>& module_registry() noexcept {
    static std::vector<ModuleIdentity> r;
    return r;
}
std::string& module_conflict_text() noexcept {
    static std::string text;
    return text;
}
}  // namespace

ModuleRegistration::ModuleRegistration(const ModuleIdentity& m) noexcept {
    std::vector<ModuleIdentity>& r = module_registry();
    const auto at = std::lower_bound(r.begin(), r.end(), m.name, [](const ModuleIdentity& a, std::string_view n) { return a.name < n; });
    if (at != r.end() && at->name == m.name) {
        // one identity per library of a module; another version or commit under the name stays out and is named
        if (at->version != m.version || at->commit != m.commit) module_conflict_text() = "two engine modules are named " + std::string(m.name) + ": " + std::string(at->version) + "+" + std::string(at->commit) + " and " + std::string(m.version) + "+" + std::string(m.commit);
        return;
    }
    r.insert(at, m);
}

std::span<const ModuleIdentity> modules() noexcept { return module_registry(); }
std::string module_conflict() { return module_conflict_text(); }

std::string engine_key(std::string_view commit, std::span<const ModuleIdentity> modules) {
    std::string key(commit);
    if (modules.empty()) return key;
    std::vector<std::string> lines;
    for (const ModuleIdentity& m : modules) lines.push_back(std::string(m.name) + " " + std::string(m.version) + " " + std::string(m.commit) + "\n");
    std::sort(lines.begin(), lines.end());
    std::string text;
    for (const std::string& l : lines) text += l;
    return key + "-m" + sha256(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())).hex().substr(0, 12);
}
std::string engine_key() { return engine_key(build_commit(), modules()); }

namespace {
std::vector<std::string_view>& server_only_registry() noexcept {
    static std::vector<std::string_view> r;
    return r;
}
}  // namespace
ServerOnlyLibrary::ServerOnlyLibrary(std::string_view mark) noexcept { server_only_registry().push_back(mark); }
std::span<const std::string_view> server_only_libraries() noexcept { return server_only_registry(); }

#define JAGE_VERSION_TEXT2(x) #x
#define JAGE_VERSION_TEXT(x) JAGE_VERSION_TEXT2(x)

std::string_view build_platform() noexcept { return platform_descriptor::kBuildPlatform; }

std::string_view build_compiler() noexcept {
#if defined(__clang__) && defined(_MSC_VER)
    return "clang-cl " JAGE_VERSION_TEXT(__clang_major__) "." JAGE_VERSION_TEXT(__clang_minor__) "." JAGE_VERSION_TEXT(__clang_patchlevel__);
#elif defined(__clang__) && defined(__apple_build_version__)
    return "apple-clang " JAGE_VERSION_TEXT(__clang_major__) "." JAGE_VERSION_TEXT(__clang_minor__) "." JAGE_VERSION_TEXT(__clang_patchlevel__);
#elif defined(__clang__)
    return "clang " JAGE_VERSION_TEXT(__clang_major__) "." JAGE_VERSION_TEXT(__clang_minor__) "." JAGE_VERSION_TEXT(__clang_patchlevel__);
#elif defined(_MSC_VER)
    return "msvc " JAGE_VERSION_TEXT(_MSC_FULL_VER);
#elif defined(__GNUC__)
    return "gcc " JAGE_VERSION_TEXT(__GNUC__) "." JAGE_VERSION_TEXT(__GNUC_MINOR__) "." JAGE_VERSION_TEXT(__GNUC_PATCHLEVEL__);
#else
    return "unknown";
#endif
}

}  // namespace jage::core
