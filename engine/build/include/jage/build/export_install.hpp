#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/player_list.hpp"

// Export packages on the builder's side, jage::export_feed (manual 28, "Export packages"): packed, installed, verified, listed, removed; a player links none of it.
namespace jage::build {

struct ExportPackOptions {
    std::string runtime;             // a player runtime folder with its runtime.json
    std::string out;                 // the archive file; or
    std::string feed;                // a folder feed: the archive goes into it and its index names it
    std::string access = "public";
    std::string compatible;          // "<from>..<below>"; empty: bound to the runtime's engine commit
    std::string engine_version;      // the version the package names; empty: this engine's
    std::uint32_t keep = 0;          // with feed: the newest packages of its kind, platform and class the feed keeps, released versions beside them; 0 keeps all
    std::vector<std::string> keep_commits;  // with keep: commits whose packages stay as well and do not count, beside the feed's keep list
    std::vector<std::string> hosts;  // empty: every desktop system whose jage builds its shaders
    std::string exporter;            // a plug-in descriptor: the platform's exporter as a module per host system (manual 28, "Exporter plug-ins")
    std::string listed;              // a players.json of this engine: the package carries no signature, and its row goes into this list (manual 28, "The players of a release")
    std::string address;             // with listed: the folder on the web its archive is loaded from
    std::string signing_key;         // an Ed25519 seed as hex; empty: JAGE_EXPORT_SIGNING_KEY, else the class's development key
};
[[nodiscard]] bool pack_export(const ExportPackOptions& o, ExportPackResult& out, std::string& error);

struct ExportInstallOptions {
    std::string from;      // an archive, or a folder feed
    std::string platform;  // from a folder feed: the platform to install
    std::string key_file;  // a vendor class's key, kept below the home for the builds after
    std::string home;      // empty: export_home()
};
[[nodiscard]] bool install_export(const ExportInstallOptions& o, InstalledExport& out, std::string& error);
// An archive checked as an install checks it, nothing written.
[[nodiscard]] bool verify_export_archive(std::string_view archive, std::string_view key_file, std::string_view home, InstalledExport& out, std::vector<std::string>& mismatches, std::string& error);
// The installed package's signature, compatibility and every file; `mismatches` names each file that differs, is missing or is not listed.
[[nodiscard]] bool verify_export(std::string_view home, std::string_view platform, InstalledExport& out, std::vector<std::string>& mismatches, std::string& error);
// This engine version's installed packages by platform; one that does not read is a line of `problems`.
[[nodiscard]] bool list_exports(std::string_view home, std::vector<InstalledExport>& out, std::vector<std::string>& problems, std::string& error);
[[nodiscard]] bool remove_export(std::string_view home, std::string_view platform, std::string& error);
// The same; `removed` is the folder it took away.
[[nodiscard]] bool remove_export(std::string_view home, std::string_view platform, std::string& removed, std::string& error);
[[nodiscard]] bool remove_export_key(std::string_view home, std::string_view access, std::string& error);
// From a folder feed or a feed service: the package downloaded, checked against the index, verified and only then installed.
// `passed_over`: the feed could not be reached or offers no package of the platform, and the next configured feed may be asked; never after a refusal.
[[nodiscard]] bool install_export_from_feed(std::string_view home, const FeedSource& source, std::string_view platform, std::span<const std::string> key_files, InstalledExport& out,
                                            std::string& error, bool* passed_over = nullptr, ProgressSink* progress = nullptr);
// The feeds in their order: the first that offers the platform installs it, `feed` its name; a feed that refuses (signature, hash, downgrade) stops the install. The refusal is one line.
[[nodiscard]] bool install_export_from_sources(std::string_view home, std::span<const FeedSource> sources, std::string_view platform, std::span<const std::string> key_files, InstalledExport& out,
                                               std::string& feed, std::string& error, ProgressSink* progress = nullptr);
// The same over the configured feeds of the home.
[[nodiscard]] bool install_export_from_feeds(std::string_view home, std::string_view platform, std::span<const std::string> key_files, InstalledExport& out, std::string& error,
                                             ProgressSink* progress = nullptr);
// The players of this engine's own list that `platform` names, for a platform with several ABIs those of `abis`: each fetched from the release once, held against the list and
// installed; one that is installed and whole stays. `named` false: the list names none, and a feed may be asked.
[[nodiscard]] bool install_listed_players(std::string_view home, std::string_view platform, std::span<const std::string> abis, std::vector<InstalledExport>& out, bool& named, std::string& error,
                                          ProgressSink* progress = nullptr);
// The provider of engine parts a command sets: fetch_part_for_command and, by its name in the list, a player of this engine.
[[nodiscard]] bool engine_lacks(std::string_view part);
[[nodiscard]] bool fetch_for_command(std::string_view part, std::string& error);
// The players of this engine's own list that `platform` needs for `abis` and that are not installed or not whole.
[[nodiscard]] std::vector<ListedPlayer> missing_players(std::string_view platform, std::span<const std::string> abis);
// What a person types to get it.
[[nodiscard]] std::string fetch_command(const ListedPlayer& player);
// A platform for this user and engine: installed, available, needs-licence, needs-key (a whole vendor class, platform empty: its key missing, or the kept one no longer
// verifying its index) or not-offered. `abis`: what the project builds for on a platform with several, by default what a new project does.
struct PlatformState {
    std::string platform, display_name, state, access, feed, file, detail;
    std::uint64_t size = 0;  // bytes of the archive a feed index or the engine's list names, for available and needs-licence; 0 otherwise
    bool listed = false;     // available from the release of this engine, without a feed
};
[[nodiscard]] bool platform_states(std::string_view home, const std::vector<FeedSource>& sources, std::span<const std::string> key_files, std::vector<PlatformState>& out,
                                   std::vector<std::string>& problems, std::string& error, std::span<const std::string> abis = {});

}  // namespace jage::build
