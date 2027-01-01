#pragma once
// A platform's module: the checks of what this machine needs to build and run for it, read by jage doctor (manual 28, "Platform modules").
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/doctor.hpp"
#include "jage/core/registry.hpp"

namespace jage::build {

using Finding = core::Finding;
class ProgressSink;

// One run of a host tool as a check sees it: whether it started, ran over its limit and was ended, its exit code, its output and its error stream.
struct ToolAnswer {
    bool started = false, timed_out = false;
    int exit_code = -1;
    std::string output, errors;
};
// Runs a host tool for a check, no input, ended after `seconds` on every system; a test passes its own.
using ToolCall = std::function<ToolAnswer(std::string_view program, std::span<const std::string> args, int seconds)>;
[[nodiscard]] ToolAnswer call_tool(std::string_view program, std::span<const std::string> args, int seconds);

// One host's archive of a tool part, as its publisher serves it (manual 28, "Platform modules"); `host` is a tool_host() name, empty for every host.
struct ToolArchive {
    std::string_view host, url, file, sha256;
    std::uint64_t size = 0;
    std::uint64_t unpacked = 0;     // bytes of the unpacked files, a link not counted; what an install needs free beside the download
    std::string_view format;        // zip, tar.gz, or file: the download is the tool itself, placed in the part's folder by its name
    int strip = 0;                  // leading folders dropped when it is unpacked
    std::string_view home_subpath;  // the tool's root below the part's folder; empty: the folder itself
    std::span<const std::string_view> tools;  // files below the root a build starts, checked by the quick check
};
// A line "key=value" the unpacked part has to hold in `file`, relative to its root.
struct ToolVersionKey {
    std::string_view file, key, value;
};
struct ToolPart {
    std::string_view id, title, version;
    std::string_view licence;  // the id of its licence among the module's licences()
    std::string_view folder;   // below the tool home
    std::span<const ToolArchive> archives;
    std::span<const ToolVersionKey> version_keys;
    bool csharp_only = false;  // a project without C# does not need it
    bool shared_folder = false;  // one folder for every revision (an SDK's layout): a newer revision installed there serves
    bool on_request = false;     // one kind of build needs it (bundletool: a store bundle): never missing for a project, installed by its id or with the module
};
inline constexpr std::string_view kSingleFileFormat = "file";
// A licence a module's parts name: `accept` asks the user to accept its text, read from the module's licence source, before an install.
struct ToolLicence {
    std::string_view id, title, terms_url;
    bool accept = false;
};

// What a module's fix works with: the export home and project of its check, a folder of archives in place of the network, where it reports its steps.
struct ModuleFix {
    std::string_view home, project, archives;
    ProgressSink* progress = nullptr;
};

class PlatformModule {
public:
    virtual ~PlatformModule() = default;
    [[nodiscard]] virtual std::string_view platform() const = 0;
    // The tools it downloads; empty: nothing to download.
    [[nodiscard]] virtual std::span<const ToolPart> parts() const;
    // Where the texts of the licences to accept are read from (a URL); empty: none.
    [[nodiscard]] virtual std::string_view licence_source() const;
    [[nodiscard]] virtual std::span<const ToolLicence> licences() const;
    // Whether this machine's environment already provides every part a build needs (`csharp`: a C# game's parts too); `where` says what it found.
    [[nodiscard]] virtual bool environment_ready(bool csharp, std::string& where) const;
    // This machine's findings for the platform; each id is a name of the module's own ("ios-platform"), `project` empty: none.
    virtual void check(std::string_view home, std::string_view project, std::vector<Finding>& out) const = 0;
    // Runs the fix of a runnable finding `check` reports; false with the reason.
    [[nodiscard]] virtual bool fix(const ModuleFix& with, std::string_view finding, std::string& done, std::string& error) const;
};

struct PlatformModuleEntry {
    std::string_view platform;
    const PlatformModule* module = nullptr;
};
// The modules, one static registry of build: a platform registered twice keeps the first by site.
extern core::Registry<PlatformModuleEntry> platform_module_registry;
#define JAGE_PLATFORM_MODULE(name, module) JAGE_REGISTER(::jage::build::platform_module_registry, ::jage::build::PlatformModuleEntry{name, &(module)})
[[nodiscard]] const PlatformModule* find_platform_module(std::string_view platform) noexcept;
// Whether the finding is about the tool that links a finished game's C#, which a test build does without: native-linker, on Linux native-compiler.
[[nodiscard]] bool links_finished_csharp(const Finding& f) noexcept;
// jage engine module fix: the finding (its local id, or platform.<p>.<id>) checked now, refused unless it is runnable, its fix run and the module checked again;
// `finding` gets the full id, `after` the findings after the fix with the doctor's ids.
[[nodiscard]] bool run_module_fix(const PlatformModule& module, const ModuleFix& with, std::string& finding, std::string& done, std::vector<Finding>& after, std::string& error);

// The tool home, shared by every installed engine: <home>/tools, `home` empty the export home.
[[nodiscard]] std::string tool_home(std::string_view home = {});
// This machine as the pin tables name hosts: macos-arm64, linux-x64, windows-x64 (other systems and architectures by the same form).
[[nodiscard]] std::string tool_host();
[[nodiscard]] const ToolArchive* archive_for_host(const ToolPart& part, std::string_view host);

// .jage-part.json, written into a part's folder as its install's last step before the rename (manual 28, "Platform modules").
inline constexpr std::string_view kToolPartFile = ".jage-part.json";
inline constexpr std::string_view kToolPartFormat = "jage-tool-part";
inline constexpr std::int64_t kToolFormatVersion = 1;  // of every file of the tool home this engine writes
struct ToolPartRecord {
    std::string id, version, host, archive_sha256;
    std::uint64_t files = 0, bytes = 0;  // of the tree below the folder, the record not counted
};
enum class ToolPartState : std::uint8_t { Missing, Installed, Newer, Broken };  // Newer: written by a newer engine, left as it is
[[nodiscard]] ToolPartState read_tool_part(std::string_view folder, ToolPartRecord& out, std::string& error);
[[nodiscard]] std::string tool_part_folder(std::string_view tool_home, const ToolPart& part);
// The tool's root: the folder and the host archive's home_subpath.
[[nodiscard]] std::string tool_part_root(std::string_view tool_home, const ToolPart& part, std::string_view host);
// Every version key of the part holds below `root`; false names the first that does not.
[[nodiscard]] bool check_version_keys(std::string_view root, const ToolPart& part, std::string& error);
// The quick check of a build: the record is this part's at its version, the version keys hold, each tool of the host's archive is a file that is not empty;
// in a shared folder a newer revision's record passes with its tool files, its version keys being its own.
[[nodiscard]] bool quick_check_part(std::string_view tool_home, const ToolPart& part, std::string& error);

// jage doctor's scope:`platforms` empty takes every platform this engine builds, where a platform's error is a warning; `home` empty the export home.
[[nodiscard]] core::DoctorScope doctor_scope(std::span<const std::string> platforms, std::string_view project, bool offline, std::string_view home = {});

}  // namespace jage::build
