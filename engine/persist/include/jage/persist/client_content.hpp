#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/persist/updater.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/index.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets { class Database; }
namespace jage::replication { class Session; class ClientReplication; }

// The client's half of a content patch of a streamed world (manual 33, "Content patches on the client").
namespace jage::persist {

// A release both builds of it share: its sequence and the identity of the streamed world, the units and their chunk directories.
struct ContentRelease {
    std::uint64_t sequence = 0;
    std::uint8_t world[32] = {};
};
// The server's release, server to client: at admission and after each patch.
struct ZoneRelease {
    std::uint64_t sequence = 0;
    std::uint8_t world[32] = {};
};
// The client's release, client to server: what it runs once it took the server's.
struct ClientRelease {
    std::uint64_t sequence = 0;
    std::uint8_t world[32] = {};
};

// The world version: SHA-256 over the grid and every unit's name, layer and chunk directory digest (identical in a server and a client build).
[[nodiscard]] core::Sha256 world_version(const streaming::WorldIndex& index);
[[nodiscard]] std::string world_index_path(std::string_view content_root, std::string_view world);
// A unit's package in a build's content table: streaming/<world>/<target>/<unit>.jagechunk.
[[nodiscard]] std::string package_path(std::string_view world, std::string_view target, std::string_view unit);

struct ClientContentOptions {
    std::string base;          // the client build's folder (manifest.json, manifest.sig), or a project folder
    std::string content_root;  // where the game reads its content; the patch is mounted there
    std::string trusted_key;   // the manifest key as hex; empty: the build's trusted key
    std::string cache;         // the hash cache directory
    std::string origin;        // where the client's releases come from (HTTP, HTTPS or a folder)
    std::string platform;      // empty: this build's
    std::string world;         // the streamed world; empty: none
    double retry_seconds = 10; // a failed fetch of the server's release is tried again after this long
    std::function<std::shared_ptr<assets::Database>()> open_database;  // under the fetch thread preview, null refuses the release
    std::function<bool()> after_step;  // fault injection in tests: the updater's, after each file of a kept release
};

enum class ContentState : std::uint8_t { Current = 0, Fetching = 1, Fetched = 2, Failed = 3 };
[[nodiscard]] std::string_view content_state_name(ContentState s) noexcept;

struct ClientContentCounters {
    std::uint64_t fetches = 0, applied = 0, failed = 0, retries = 0, fetched_bytes = 0;
    std::int64_t fetch_ns = 0, apply_ns_max = 0;
    ResumeReport resumed;
};

class ClientContent {
public:
    explicit ClientContent(ClientContentOptions options);
    ~ClientContent();  // waits for a fetch in flight
    ClientContent(const ClientContent&) = delete;
    ClientContent& operator=(const ClientContent&) = delete;

    // Before the game reads its content: the base, then the release applied last time (a damaged cached package fetched again).
    [[nodiscard]] bool open(std::string& error);
    // At a start, before the world is read: the origin's release taken now when it is newer than the running one.
    [[nodiscard]] bool take_newest(std::string& error);
    // The server's release: fetched on a thread of its own when it is newer than the running one.
    void announce(const ContentRelease& release);
    // The origin's newest release fetched on the thread now (C# Updates.Apply); false with the reason when it cannot start.
    [[nodiscard]] bool apply_newest(std::string& error);
    [[nodiscard]] bool busy() const noexcept;  // a fetch in flight
    // The frame thread, no file call: a staged release activated; true when the running release changed, then the caller swaps its world's packages.
    [[nodiscard]] bool poll();  // a failed fetch shows in state(), error() and an error diagnostic
    // Once poll returned true: the new release's world index, parsed on the fetch thread; null without a world.
    [[nodiscard]] std::unique_ptr<streaming::WorldIndex> take_index() noexcept { return std::move(next_index_); }

    [[nodiscard]] std::shared_ptr<assets::Database> take_database() noexcept { return std::move(next_database_); }

    [[nodiscard]] ContentRelease running() const noexcept { return running_; }
    [[nodiscard]] ContentRelease wanted() const noexcept { return wanted_; }
    [[nodiscard]] ContentState state() const noexcept { return state_.load(); }
    [[nodiscard]] const std::string& error() const noexcept JAGE_LIFETIMEBOUND { return error_; }
    [[nodiscard]] const ClientContentCounters& counters() const noexcept JAGE_LIFETIMEBOUND { return counters_; }
    [[nodiscard]] Updater& updater() noexcept JAGE_LIFETIMEBOUND { return *updater_; }
    [[nodiscard]] const ClientContentOptions& options() const noexcept JAGE_LIFETIMEBOUND { return options_; }
    [[nodiscard]] core::json::Value status() const;
    [[nodiscard]] core::json::Value chunk_sequences() const;  // each unit's client package by the release that brought it
    [[nodiscard]] const std::vector<std::string>& last_changed() const noexcept JAGE_LIFETIMEBOUND { return last_changed_; }

    struct Fetch;

private:
    bool refresh_world(std::string& error);
    bool check_release(const UpdatePlan& plan, std::unique_ptr<streaming::WorldIndex>& next, core::Sha256& version, std::string& error) const;
    bool activate_staged();
    void join();
    void start_fetch(std::uint64_t want);
    void fail(std::string why);
    ClientContentOptions options_;
    std::unique_ptr<Updater> updater_;
    ContentRelease running_{}, wanted_{};
    std::atomic<ContentState> state_{ContentState::Current};
    std::string error_;
    ClientContentCounters counters_;
    std::unique_ptr<Fetch> fetch_;
    std::int64_t next_retry_ = 0;
    std::vector<std::string> last_changed_;
    std::unique_ptr<streaming::WorldIndex> next_index_;
    std::shared_ptr<assets::Database> next_database_;
};

// The player's content of its streamed world, which the script ABI's updates_request serves; null without one.
[[nodiscard]] ClientContent* active_client_content() noexcept;
void set_active_client_content(ClientContent* content) noexcept;

// Every step of a client session: the server's announcements handed to `content`, the running release sent back.
void follow_releases(replication::Session& client, ClientContent& content);
void answer_releases(replication::ClientReplication& client, ClientContent& content, ContentRelease& answered);

}  // namespace jage::persist

JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ZoneRelease, "ZoneRelease");
JAGE_SCHEMA_TRAITS_NAMED(jage::persist::ClientRelease, "ClientRelease");

JAGE_FP_STRICT_END
