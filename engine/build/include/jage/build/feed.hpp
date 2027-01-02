#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/export_package.hpp"
#include "jage/core/progress.hpp"

// The feeds a user reads, the engines installed from them and the access file (manual 28, "Feeds"; manual 01, "Engine packages"); the package library jage::packages.
namespace jage::build {

// A feed this user reads: a folder feed of one class, or the URL of a feed service.
struct FeedSource {
    std::string name;        // lower-case letters, digits and hyphens
    std::string location;    // a folder, or https://host[:port][/path]; plain http only to this machine
    std::string token_file;  // a service's access token, read at each use and never copied
    std::string pin;         // the service certificate's SHA-256 as 64 hex digits; empty: the system's trust store
};
[[nodiscard]] bool is_feed_url(std::string_view s) noexcept;
// https anywhere, plain http only to a literal loopback address, no query: a token never crosses a network in the clear.
[[nodiscard]] bool check_feed_url(std::string_view url, std::string& error);

// An access file (<name>.jageaccess, manual 28 "Feeds a user reads"): service, token, pin and expiry in one file of its holder's alone.
inline constexpr std::string_view kAccessFormat = "jage-feed-access";
inline constexpr std::string_view kAccessExtension = ".jageaccess";
inline constexpr std::uint64_t kMaxAccessBytes = 1024;
struct FeedAccess {
    std::string feed, token, pin, account;
    std::int64_t expires = 0;  // Unix seconds
};
// The file's text; empty when it would be larger than kMaxAccessBytes.
[[nodiscard]] std::string write_feed_access(const FeedAccess& access);
[[nodiscard]] bool read_feed_access(std::string_view path, FeedAccess& out, std::string& error);
// The token of a feed service's token file as every request reads it, at `now` (Unix seconds): owner-only either way, an access file for this
// feed and not expired, else a plain token; `access` gets an access file's feed, account and expiry, never its token. The error names the file, never the token.
[[nodiscard]] bool read_feed_token(const FeedSource& source, std::int64_t now, std::string& token, std::string& pin, FeedAccess* access, std::string& error);
// The command that makes a refused token or access file readable again: chmod 600 or the icacls line for one others may read, the file itself for a link; empty otherwise.
[[nodiscard]] std::string feed_token_remedy(std::string_view path);
// The feed an access file names, its token file the access file itself, narrowed to its owner first; `name` empty names it after the account.
[[nodiscard]] bool feed_source_from_access(std::string_view path, std::string_view name, FeedSource& out, std::string& error);
[[nodiscard]] bool read_feed_sources(std::string_view home, std::vector<FeedSource>& out, std::string& error);
[[nodiscard]] bool add_feed_source(std::string_view home, const FeedSource& source, std::string& error);
// The source gone with the generations remembered for its location.
[[nodiscard]] bool remove_feed_source(std::string_view home, std::string_view name, std::string& error);
// --from: a configured feed's name, a folder or a URL; a URL's token comes from `token_file`, else JAGE_EXPORT_TOKEN names its file.
[[nodiscard]] bool resolve_feed(std::string_view home, std::string_view from, std::string_view token_file, std::string_view pin, FeedSource& out, std::string& error);

// What a feed offers this user: the index of every class it may read, each verified with its class's key and no older than one read before.
struct FeedView {
    std::string location, account;
    std::vector<FeedIndex> classes;
    std::vector<std::string> needs_key;           // vendor classes the account may read whose key this user does not hold
    std::vector<std::pair<std::string, std::string>> key_refused;  // vendor classes whose kept key does not verify their index, with the reason: a new key or a changed index
    std::vector<std::string> licensed_platforms;  // what the licensed class offers, told to an account without it
    std::vector<std::pair<std::string, std::uint64_t>> licensed_sizes;  // of those platforms, the archive bytes of the package this engine would take
};
// The key files given for vendor classes, each read: `problems` names one that does not read or carries no vendor key; true when all read.
[[nodiscard]] bool check_key_files(std::span<const std::string> key_files, std::vector<std::string>& problems);
// `key_files`: vendor classes' key files, each used for its own class. `remember`: an install's read, whose generations a later read may not go below.
// `unreachable`: the folder is not there or the service did not answer. The classes come in the client's own order: vendor classes, licensed, public.
[[nodiscard]] bool read_feed_view(std::string_view home, const FeedSource& source, std::span<const std::string> key_files, FeedView& out, std::string& error, bool remember = false,
                                  bool* unreachable = nullptr, bool editor = false);

// Where a long install reports the step it is in and the bytes of it done of `total` (0: not known); the feed client reports from its read loop.
// A report that returns false stops the install before its next step, which then fails with kProgressStopped.
class ProgressSink {
public:
    virtual ~ProgressSink() = default;
    virtual bool report(std::string_view step, std::uint64_t done, std::uint64_t total) = 0;
};
inline constexpr std::string_view kProgressStopped = "stopped: nothing reads the progress records any more";
// A report to `progress` when there is one; false with kProgressStopped as the error when it says stop.
[[nodiscard]] inline bool report_progress(ProgressSink* progress, std::string_view step, std::uint64_t done, std::uint64_t total, std::string& error) {
    if (progress == nullptr || progress->report(step, done, total)) return true;
    error = std::string(kProgressStopped);
    return false;
}

// The sink of a command run with --progress: each report one progress record; a reader that is gone stops the install.
class ProgressRecords final : public ProgressSink {
public:
    explicit ProgressRecords(core::Progress& records) noexcept : records_(records) {}
    bool report(std::string_view step, std::uint64_t done, std::uint64_t total) override { return records_.step(step, done, total); }
private:
    core::Progress& records_;
};

[[nodiscard]] bool install_engine_from_feed(std::string_view home, const FeedSource& source, const EngineInstallOptions& options, InstalledEngine& out, std::string& error,
                                            ProgressSink* progress = nullptr);
// The engine of `options.commit` or `options.version` from the first configured feed that offers it; the refusal names each feed's answer and --from.
[[nodiscard]] bool install_engine_from_feeds(std::string_view home, const EngineInstallOptions& options, InstalledEngine& out, std::string& error, ProgressSink* progress = nullptr);

// The update of the current engine, checked and equipped by its own jage before the switch (manual 01, "Engine update").
inline constexpr std::int64_t kUpdateContractMajor = 1;  // the contract major of the commands the update reads
struct EngineUpdateOptions {
    std::string home;
    std::vector<FeedSource> sources;        // asked in this order; empty: the configured feeds
    std::uint32_t keep = 2;                 // the engines left after the switch, the new one counted; at least 1
    std::vector<std::string> keep_commits;  // never removed, such as the engines projects record: a commit, short or long, or an engine's whole name; one that names none is no error
    ProgressSink* progress = nullptr;       // each step of the update; false stops it before the switch
};
struct EngineUpdateStep {
    std::string platform;
    std::string state;   // installed, or skipped when no feed offers the new engine its package
    std::string detail;  // the folder it went to, or why it was skipped
};
struct EngineUpdateResult {
    bool updated = false;                     // false: the current engine is the newest any feed offers
    InstalledEngine engine;                   // the current engine afterwards
    std::string previous;                     // the commit that was current
    std::string previous_version;
    std::string feed;                         // the feed the new engine came from
    std::vector<EngineUpdateStep> platforms;
    std::vector<std::string> removed;         // commits removed after the switch
    std::vector<std::string> warnings;        // feeds that could not be read, engines left in place with the reason
    std::string output;                       // the end of what the new engine's jage printed when its answer stopped the update
};
[[nodiscard]] bool update_engine(const EngineUpdateOptions& o, EngineUpdateResult& out, std::string& error);

// What an engine needs of the tool home (manual 28, "Platform modules"): <home>/tools/needs/<commit>.json, written when the engine is installed or
// updated, when it installs or verifies a module, or when prune asks it; prune keeps every part the file of an installed engine names.
inline constexpr std::string_view kToolNeedsFormat = "jage-tool-needs";
struct ToolNeed {
    std::string platform, id, version, folder;  // folder below the tool home
};
[[nodiscard]] std::string tool_needs_file(std::string_view home, std::string_view commit);
// A folder below the tool home as a pin or a needs file names it: relative, parts split by /, none empty, "." or "..", no backslash or colon.
[[nodiscard]] bool tool_home_relative(std::string_view folder) noexcept;
// Asks the installed engine's own jage (engine module needs --json, `home` its export home); an engine whose contract lists no module.needs needs
// no part. `features` the contract's list when the caller read it already, else null.
[[nodiscard]] bool ask_engine_needs(std::string_view home, const InstalledEngine& engine, const std::vector<std::string>* features, std::vector<ToolNeed>& out, std::string& error);
// Writes the needs file of `commit`; one a newer engine wrote stays as it is.
[[nodiscard]] bool write_tool_needs(std::string_view home, std::string_view commit, const std::vector<ToolNeed>& needs, std::string& error);

}  // namespace jage::build
