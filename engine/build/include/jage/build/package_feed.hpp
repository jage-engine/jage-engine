#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/feed.hpp"
#include "jage/build/package_archive.hpp"

// A folder feed's project packages (manual 45, "Feeds"): packages.json and packages.sig beside the export index, signed with the project package
// key of the feed's class, written under the feed's index.lock. Tool code of jage::export_feed, which no player links.
namespace jage::build {

inline constexpr std::string_view kPackageIndex = "packages.json";
inline constexpr std::string_view kPackageIndexSignature = "packages.sig";
inline constexpr std::string_view kPackageFeedsSeen = "package-feeds-seen.json";  // below the export home: the generations of every package index read
inline constexpr std::string_view kPackageViewFormat = "jage-package-feed-view";  // what the feed service answers on /v1/package-index

// One archive of packages.json: what the resolver needs of the version, so resolving downloads no archive.
struct PackageFeedEntry {
    std::string file, name, version, access, prefix, display_name, description, licence, sha256, tree;
    std::string yanked;  // the reason; empty when not yanked
    assets::PackageRange compatible;
    std::vector<std::string> abi_layouts, platforms;
    std::vector<assets::PackageRequirement> dependencies;
    PackageParts parts;
    std::uint64_t sequence = 0, size = 0;  // sequence: the order versions came into the feed, the newest highest
};
struct PackageFeedIndex {
    std::string access;            // the feed's one class
    std::uint64_t generation = 0;  // counts the index's writes; a reader refuses one older than it has read
    std::vector<PackageFeedEntry> packages;  // sorted by file
};

// <name>-<version>.jagepackage
[[nodiscard]] std::string package_feed_file_name(std::string_view name, std::string_view version);
// A file name packages.json may name: letters, digits, '.', '+', '-' and '_', ending in .jagepackage, no leading dot and no "..".
[[nodiscard]] bool package_feed_file_name_valid(std::string_view name);
[[nodiscard]] std::string write_package_feed(const PackageFeedIndex& index);
// The index against its signatures with the project package key of the class a signature names (a vendor class: kept below `home` or one of
// `key_files`) before a byte of it is parsed; then every member checked.
[[nodiscard]] bool parse_package_feed(std::string_view text, std::span<const std::string> signatures, std::span<const std::string> key_files, std::string_view home,
                                      PackageFeedIndex& out, std::string& error);
// A folder feed's packages.json; `present` false and no error when the folder holds none. A link in the feed's place of an index file is refused.
[[nodiscard]] bool read_package_feed(std::string_view folder, std::span<const std::string> key_files, std::string_view home, PackageFeedIndex& out, bool& present,
                                     std::string& error);
// Against a downgrade, remembered in <home>/package-feeds-seen.json apart from the export index's generations.
[[nodiscard]] bool check_package_feed_generation(std::string_view home, std::string_view location, const PackageFeedIndex& index, bool remember, std::string& error);
// An entry's archive read once: a plain file inside the feed's folder, no link, its size and SHA-256 those of the index.
[[nodiscard]] bool package_feed_archive(std::string_view feed, const PackageFeedEntry& entry, std::string& archive, std::vector<std::uint8_t>& bytes, std::string& error);

// What a feed service offers an account of project packages (GET /v1/package-index): each granted class's index verified with its class's key and no older
// than one read before; a vendor class whose key this user does not hold is named in `needs_key` with nothing of it read.
struct PackageFeedView {
    std::string location, account;
    std::vector<PackageFeedIndex> classes;
    std::vector<std::string> needs_key;
    std::vector<std::string> licensed_packages;  // the names the licensed class offers, told to an account without it
    bool serves_packages = true;                 // false: a service before the route, which answers 404
};
// `remember`: no next read may go below the generations this one read. `unreachable`: the service did not answer, also by `deadline_ns` (monotonic, 0 none).
[[nodiscard]] bool read_package_feed_view(std::string_view home, const FeedSource& source, std::span<const std::string> key_files, PackageFeedView& out, std::string& error,
                                          bool remember, bool* unreachable, std::int64_t deadline_ns = 0);
// read_package_feed_view in two steps: the request alone, which touches nothing but `out` and may run on any thread, then the view of its answer.
struct PackageIndexFetch {
    std::vector<std::uint8_t> body;
    int status = 0;  // 0 without an answer
    std::string error;
    bool ok = false, unreachable = false;
};
void fetch_package_index(const FeedSource& source, std::int64_t deadline_ns, PackageIndexFetch& out);
[[nodiscard]] bool package_feed_view_of(std::string_view home, const FeedSource& source, std::span<const std::string> key_files, PackageIndexFetch fetched, PackageFeedView& out,
                                        std::string& error, bool remember, bool* unreachable);
// A feed service's archive of `entry`, fetched into memory bounded by the entry's size, its size and SHA-256 those of the entry; no file is written.
[[nodiscard]] bool package_service_archive(const FeedSource& source, const PackageFeedEntry& entry, std::string& archive, std::vector<std::uint8_t>& bytes,
                                           std::string& error, ProgressSink* progress = nullptr);

struct PublishResult {
    std::string feed;
    std::uint64_t generation = 0;            // the index's generation after the publish
    std::vector<PackagePackResult> packages;  // each archive as the feed holds it
};
// Archives verified as an install would, copied into a folder feed and named in one write of packages.json, signed with the class's key from
// JAGE_PACKAGE_SIGNING_KEY (else its development key) that verifies them; a version the feed holds is kept with its bytes, other bytes refused.
[[nodiscard]] bool publish_packages(std::string_view feed, std::span<const std::string> archives, std::string_view key_file, std::string_view home, PublishResult& out,
                                    std::string& error);

// A version's yank (manual 45, "Feeds"): the reason set in its entry, or with `undo` cleared, in one write of packages.json under the feed's lock,
// signed with the key that signed the index (JAGE_PACKAGE_SIGNING_KEY, else the class's development key); the archive stays.
struct YankResult {
    std::string feed, signing;
    std::uint64_t generation = 0;
    PackageFeedEntry entry;  // as the index holds it afterwards
};
[[nodiscard]] bool yank_package(std::string_view feed, std::string_view name, std::string_view version, std::string_view reason, bool undo, std::string_view key_file,
                                std::string_view home, YankResult& out, std::string& error);

}  // namespace jage::build
