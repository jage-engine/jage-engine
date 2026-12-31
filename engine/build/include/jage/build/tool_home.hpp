#pragma once
// The tool home of the platform modules: installing, verifying, removing and pruning their parts, the licences a user accepts and the
// files that record both, each with its format and version (manual 28, "Platform modules"). Tool code: jage and the editor link it.
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/feed.hpp"
#include "jage/build/platform_module.hpp"

namespace jage::assets { struct GamePackage; }

namespace jage::build {

inline constexpr std::string_view kToolLicencesFormat = "jage-tool-licences";
inline constexpr std::string_view kToolPinsFormat = "jage-tool-pins";
inline constexpr std::uint64_t kLicenceSourceMaxBytes = std::uint64_t{4} << 20;
inline constexpr std::size_t kLicenceTextMaxBytes = 256 * 1024;
inline constexpr std::size_t kLicencePrefixDigits = 12;  // the hash prefix --accept-licence names at least

// A module's parts, licences and licence source as an install reads them: the compiled table, or the file JAGE_TOOL_PINS names for that
// platform where test_tool_pins() reads it (the tests' archives).
class ModuleTable {
public:
    ModuleTable() = default;
    ModuleTable(const ModuleTable&) = delete;
    ModuleTable& operator=(const ModuleTable&) = delete;
    std::string platform, licence_source;
    std::vector<ToolPart> parts;
    std::vector<ToolLicence> licences;
    [[nodiscard]] const ToolPart* part(std::string_view id) const noexcept;
    [[nodiscard]] const ToolLicence* licence(std::string_view id) const noexcept;
    // Reads a jage-tool-pins file's text into the table; its views point into the table's own storage. Refused: an archive without size or a
    // SHA-256 of 64 hex digits, a part without id or version, a folder, subpath or tool path that leaves the tool home.
    [[nodiscard]] bool read_pins(std::string_view text, std::string& error);
private:
    std::deque<std::string> strings_;
    std::deque<std::vector<ToolArchive>> archives_;
    std::deque<std::vector<ToolVersionKey>> keys_;
    std::deque<std::vector<std::string_view>> tools_;
    std::string_view keep(std::string s);
};
[[nodiscard]] bool module_table(const PlatformModule& module, ModuleTable& out, std::string& error);
[[nodiscard]] bool package_module_table(const assets::GamePackage& package, ModuleTable& out, std::string& error);

// The text of the licence element `id` of a repository manifest (XML read by a bounded reader of its own): exactly one such element,
// its text with the five named entities and character references resolved, at most kLicenceTextMaxBytes.
[[nodiscard]] bool read_licence_text(std::string_view manifest, std::string_view id, std::string& text, std::string& error);

struct LicenceText {
    std::string id, title, terms_url, text, sha256, source;
    bool accepted = false;  // licences.json holds this text's hash for the id
};
// The licences the parts of `table` ask a user to accept, read from its source: the network, or <archives>/<the source's file name>.
[[nodiscard]] bool module_licences(const ModuleTable& table, std::string_view home, std::string_view archives, std::vector<LicenceText>& out, std::string& error);

struct ModuleInstallOptions {
    std::string home;                  // empty: the export home
    std::vector<std::string> parts;    // empty: every part
    std::string archives;              // a folder that holds the archives by their pinned names, in place of the network
    std::vector<std::pair<std::string, std::string>> accept;  // licence id and the hash prefix of the text the user read
    ProgressSink* progress = nullptr;
};
struct ModulePartReport {
    std::string id, title, version, folder, state;  // state: installed, present (it was there), kept (a newer revision or a newer engine's part stays)
    std::uint64_t files = 0, bytes = 0;
};
// Each part to install downloaded or read from the folder, size and SHA-256 checked, unpacked beside, keys checked, recorded, renamed into place under
// the module lock; first its licences accepted for the text the source holds now and the free space for downloads and files, parts in place need neither.
[[nodiscard]] bool install_module(const ModuleTable& table, const ModuleInstallOptions& options, std::vector<ModulePartReport>& out, std::string& error);

// A part's state for this engine: installed (its pin passes the quick check), missing, update (another version of it is installed),
// external (written by a newer engine, or a newer revision of a part kept in one folder), broken.
struct PartState {
    std::string id, title, version, installed_version, state, folder, licence;
    std::uint64_t bytes = 0;
    bool needed = true;  // a part a project without C# does not need is not, nor one a kind of build asks for (ToolPart::on_request)
    bool on_request = false;
};
[[nodiscard]] std::vector<PartState> part_states(const ModuleTable& table, std::string_view home, bool csharp);
// What a module's fix installs without asking again: the needed parts a build lacks (missing, broken, another version beside), each licence asking no acceptance
// or on this user's record; else empty. The install still checks the acceptance against the text its source holds then.
[[nodiscard]] std::vector<std::string> parts_without_asking(const ModuleTable& table, std::string_view home, bool csharp);

// The full check of every installed part of `table`: the quick check, then the file count and size of the tree against its record.
// Writes needs/<commit>.json; `findings` holds one per part.
[[nodiscard]] bool verify_module(const ModuleTable& table, std::string_view home, std::vector<Finding>& findings, std::string& error);
// Removes the folders of the named parts (empty: every part) this engine pins; `removed` lists them.
[[nodiscard]] bool remove_module(const ModuleTable& table, std::string_view home, const std::vector<std::string>& parts, std::vector<std::string>& removed, std::string& error);
// Every part this engine pins, each registered module's table (JAGE_TOOL_PINS where the tests' lock lets it), as jage engine module needs prints it.
[[nodiscard]] bool running_engine_needs(std::vector<ToolNeed>& out, std::string& error);
// Removes the part folders no engine needs: the running engine's pins and needs file, each installed engine's needs file, asked of its own jage
// and written when it has none; the needs files of engines no longer installed go, one a newer engine wrote stays. `removed` lists folders.
[[nodiscard]] bool prune_modules(std::string_view home, bool dry_run, std::vector<std::string>& removed, std::uint64_t& bytes, std::string& error);

}  // namespace jage::build
