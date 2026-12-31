#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"

namespace jage::platform {
class MountedTree;
}

// Content patches (manual 33): the signed manifest at an origin, the updater with its hash cache, the patched content tree.
namespace jage::persist {

// Packages by their SHA-256 below a directory (<dir>/<2 hex>/<64 hex>); every read and write checks the hash.
class HashCache {
public:
    explicit HashCache(std::string directory) : dir_(std::move(directory)) {}
    [[nodiscard]] const std::string& directory() const noexcept JAGE_LIFETIMEBOUND { return dir_; }
    [[nodiscard]] bool has(const core::Sha256& hash) const;
    [[nodiscard]] bool get(const core::Sha256& hash, std::vector<std::uint8_t>& out) const;
    [[nodiscard]] bool put(const core::Sha256& hash, std::span<const std::uint8_t> bytes, std::string& error);
    // Removes every package not in `keep`; the bytes freed.
    std::uint64_t prune(const std::vector<core::Sha256>& keep);
    [[nodiscard]] std::uint64_t bytes() const;
private:
    [[nodiscard]] std::string path_of(const core::Sha256& hash) const;
    std::string dir_;
};

// A content table entry of a manifest: the path below the content root and its package.
struct ContentEntry {
    std::string path;
    core::Sha256 hash;
    std::uint64_t size = 0;
};

inline constexpr std::uint64_t kMaxManifestBytes = std::uint64_t{64} << 20;  // a manifest or its signature from an origin

struct UpdatePlan {
    std::string origin;
    std::string from_build, to_build;
    std::uint64_t sequence = 0;
    std::vector<std::string> changed, added, removed;      // content paths
    std::vector<core::Sha256> fetch;                        // packages neither the base nor the cache holds
    std::vector<std::uint64_t> fetch_size;                  // each one's size as the manifest states it
    std::uint64_t fetch_bytes = 0;
    bool up_to_date = false;
    core::json::Value manifest;                             // the origin's, verified
    std::string manifest_text, signature;
};

// Whether the store patches `platform`'s content: this build's (also when empty) by its descriptor's STORE_PATCHES_CONTENT, another by its platform data.
[[nodiscard]] bool store_patches_content(std::string_view platform) noexcept;

struct UpdaterOptions {
    std::string base;                 // the running content: a built game's folder (manifest.json, manifest.sig), or a project folder
    std::string content_root;         // where the game reads its content (the mount root, or the project folder)
    std::string trusted_key;          // the Ed25519 public key as hex
    std::string cache;                // the hash cache directory
    std::string platform;             // the running platform (empty: this build's); a signed base or update names its own, and each is asked
    bool mount = true;                // false: nothing is mounted, the patched table is read through Updater::read
    std::function<bool()> after_step; // fault injection in tests: after each file of the kept release; false stops apply there as a kill would
};

// What a start found of the patch it applied last time.
struct ResumeReport {
    bool applied = false;                          // a patch was applied before this start
    std::uint64_t sequence = 0;                    // its release
    std::uint32_t verified = 0, damaged = 0, missing = 0, refetched = 0;
    std::uint64_t verified_bytes = 0, refetched_bytes = 0;
    std::int64_t verify_ns = 0;
};

// A release made durable and ready to run (Updater::stage): its folder written, its table and tree built off the frame.
struct StagedRelease {
    UpdatePlan plan;   // the plan it was staged from
    std::string name;  // its folder under <cache>/applied
    struct Impl;       // the next table, its since map and its built tree; private to the updater
    std::shared_ptr<Impl> impl;
    [[nodiscard]] bool valid() const noexcept { return impl != nullptr; }
};

// Fetches, verifies and mounts a content patch; a changed runtime or code is a build patch, never applied here.
class Updater {
public:
    explicit Updater(UpdaterOptions options);
    ~Updater();
    [[nodiscard]] bool check(std::string_view origin, UpdatePlan& plan, std::string& error);
    [[nodiscard]] bool download(UpdatePlan& plan, std::string& error);
    // Disk work on any one thread: the release's folder and `current` written durably, its tree built; the running table untouched.
    // prepare sees the proposed mount on this thread only and can refuse it before the restart record changes.
    [[nodiscard]] bool stage(const UpdatePlan& plan, StagedRelease& out, std::string& error, const std::function<bool()>& prepare = {});
    // The owner's thread, no file call: the staged tree mounted and the running table switched to it.
    void activate(StagedRelease&& staged);
    // Disk work on any one thread after activate: the releases before the running one removed, the hash cache pruned.
    void sweep();
    // stage, activate and sweep on the calling thread. stage, activate and sweep never run at the same time.
    [[nodiscard]] bool apply(const UpdatePlan& plan, std::string& error);
    // The kept patch's plan, every cached package checked by its hash; a bad one in `fetch` from `origin`. Empty error: none kept.
    [[nodiscard]] bool recover(std::string_view origin, UpdatePlan& plan, ResumeReport& report, std::string& error);
    // recover, download and apply after a restart, never the base in the kept patch's place; empty error: none kept.
    [[nodiscard]] bool resume(std::string_view origin, ResumeReport& report, std::string& error);
    [[nodiscard]] std::uint64_t base_sequence() const noexcept { return base_sequence_; }
    // The release that brought a path's running package (the base's for an unchanged one); 0 for a path not in the table.
    [[nodiscard]] std::uint64_t since(std::string_view path) const;
    // A download stops between packages once the flag is set (a superseded fetch, a closing game).
    void set_cancel(const std::atomic<bool>* cancel) noexcept { cancel_ = cancel; }
    [[nodiscard]] const std::string& build() const noexcept JAGE_LIFETIMEBOUND { return current_build_; }
    [[nodiscard]] std::uint64_t sequence() const noexcept { return current_sequence_; }
    [[nodiscard]] const HashCache& cache() const noexcept JAGE_LIFETIMEBOUND { return cache_; }
    [[nodiscard]] std::string world_version() const;   // the content identity of the running table
    // The running manifest: the applied patch's, else the base's (null without one, a project folder's base).
    [[nodiscard]] const core::json::Value& manifest() const noexcept JAGE_LIFETIMEBOUND { return current_manifest_; }
    // A path of the running table whose package is not the base's: its bytes from the hash cache. `from_base` when the base holds it unchanged.
    [[nodiscard]] bool read(std::string_view path, std::vector<std::uint8_t>& out, bool& from_base, std::string& error) const;
    // A path's bytes as the base holds them, read below the patch's mount: a release that brings a base package back.
    [[nodiscard]] bool read_base(std::string_view path, std::vector<std::uint8_t>& out) const;
    // The same for a downloaded plan before it is applied, so a caller validates what the release would install.
    [[nodiscard]] bool read_planned(const UpdatePlan& plan, std::string_view path, std::vector<std::uint8_t>& out, bool& from_base, std::string& error) const;
private:
    bool load_base(std::string& error);
    // Why a store policy refuses an update: the signed base's platform, the update's, the caller's; empty: none does
    [[nodiscard]] std::string store_refusal(const core::json::Value* update) const;
    bool verified(const UpdatePlan& plan, core::json::Value& out, std::string& error) const;  // the plan's text against its signature
    UpdaterOptions options_;
    HashCache cache_;
    std::map<std::string, ContentEntry> base_, current_;
    std::map<std::string, std::uint64_t, std::less<>> since_;
    const std::atomic<bool>* cancel_ = nullptr;
    core::json::Value current_manifest_;
    std::string current_build_, base_build_, base_runtime_, base_code_, base_platform_, current_content_;
    std::string current_name_;                       // the running release's folder under <cache>/applied; empty before one is activated
    std::shared_ptr<StagedRelease::Impl> retired_;   // the table and tree activate replaced, freed by sweep
    std::uint64_t current_sequence_ = 0, base_sequence_ = 0;
    bool loaded_ = false, mounted_ = false;
    std::shared_ptr<const platform::MountedTree> mounted_tree_, below_;  // our mount and the game's under it, found again without RTTI
};

// An origin's file over HTTP(S) or from a folder; more than `max_bytes` is refused before it is held.
[[nodiscard]] bool fetch_url(std::string_view url, std::vector<std::uint8_t>& out, std::string& error, std::uint64_t max_bytes = kMaxManifestBytes);

}  // namespace jage::persist
