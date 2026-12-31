#pragma once
#include "jage/framework/platform_services.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/adapter.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <optional>

JAGE_FP_STRICT_BEGIN
namespace jage::framework {
using Bytes = std::vector<std::uint8_t>;
enum class StorageKind { Desktop, Steam, Web, ICloud, Android, PlayGames };
enum class Version { Local, Backup, Remote };
enum class SyncState { LocalOnly, Syncing, Synced, Offline, Conflict };
struct StorageCapabilities {
    bool cloud, remote_read, persists_after_commit;
    std::uint64_t max_container_bytes;
};
struct StorageMetadata {
    std::map<std::string, std::string> values;
    Bytes icon;
};
struct StorageInfo {
    StorageMetadata metadata;
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    std::map<std::string, std::uint64_t> blobs;
};
struct StorageSpace {
    std::int64_t free = -1, quota = -1, used = 0;
    [[nodiscard]] std::int64_t available() const;
};

struct CloudGateway {
    std::function<std::string()> account;
    std::function<SyncState(std::string_view)> state;
    std::function<PlatformResult(std::vector<std::string>&)> list;
    std::function<PlatformResult(std::string_view, bool remote, Bytes&)> read;
    std::function<PlatformResult(std::string_view, const Bytes&, const StorageMetadata&, bool resolve)> replace;
    std::function<PlatformResult(std::string_view)> remove;
    std::function<StorageSpace()> space;
    bool background_commits = false;
};

[[nodiscard]] bool storage_name(std::string_view name);
[[nodiscard]] std::string storage_user(std::string_view account, std::size_t limit = 64);
[[nodiscard]] std::string decode_storage_user(std::string_view id);
[[nodiscard]] StorageKind local_storage_kind();
[[nodiscard]] CloudGateway icloud_documents(std::string identifier = {});

struct StorageBatch {
    std::map<std::string, std::optional<Bytes>> changes;
    std::optional<StorageMetadata> metadata;
    std::optional<std::uint64_t> expected_bytes;
};

class StorageCommit {
public:
    [[nodiscard]] std::optional<PlatformResult> result() const;
    PlatformResult wait() const;
private:
    friend class Storage;
    StorageCommit() = default;
    std::shared_ptr<std::atomic<int>> status_ = std::make_shared<std::atomic<int>>(-1);
};

struct StorageTransaction : StorageBatch {
    StorageTransaction() = default;
    StorageTransaction(const StorageTransaction&) = delete;
    StorageTransaction& operator=(const StorageTransaction&) = delete;
    ~StorageTransaction();
    PlatformResult commit(bool automatic = false);
    void cancel();
    [[nodiscard]] bool closed() const { return !apply_; }
private:
    friend class Storage;
    friend class KeyValueStore;
    bool preserve_backup_ = false;
    std::function<PlatformResult(bool)> apply_;
};

class Storage {
public:
    explicit Storage(std::string root = {}, StorageKind kind = local_storage_kind(), CloudGateway cloud = {},
                     jage::platform::WriteBudget budget = jage::platform::write_budget());
    [[nodiscard]] StorageKind kind() const;
    [[nodiscard]] std::string primary() const;
    [[nodiscard]] std::vector<std::string> users() const;
    [[nodiscard]] StorageCapabilities capabilities(std::string_view user) const;
    using Notification = std::function<void(std::string_view user, std::string_view container)>;
    Notification conflict_detected, external_change;
    PlatformResult sync(std::string_view user, SyncState& result);
    [[nodiscard]] bool signed_in(std::string_view user) const;
    [[nodiscard]] SyncState state(std::string_view user, std::string_view container = {}) const;
    [[nodiscard]] StorageSpace space(std::string_view user) const;
    PlatformResult list(std::string_view user, std::vector<std::string>& names) const;
    PlatformResult info(std::string_view user, std::string_view container, StorageInfo& out, Version version = Version::Local) const;
    PlatformResult read(std::string_view user, std::string_view container, std::string_view blob, Bytes& out, Version version = Version::Local) const;
    PlatformResult begin(std::string_view user, std::string_view container, StorageTransaction& tx, bool create = true, bool merge = false);
    [[nodiscard]] bool supports_background_commits(std::string_view user) const;
    [[nodiscard]] StorageCommit commit_async(std::string user, std::string container, StorageBatch batch,
                                             bool create = true, bool merge = false, bool automatic = false);
    [[nodiscard]] bool pending() const;
    void drain() const;
    PlatformResult write(std::string_view user, std::string_view container, std::string_view blob, Bytes data, bool automatic = false);
    PlatformResult erase(std::string_view user, std::string_view container, std::string_view blob = {});
    PlatformResult resolve(std::string_view user, std::string_view container, Version side);
    PlatformResult conflicts(std::string_view user, std::vector<std::string>& names) const;
    std::function<bool()> persist_files;
    PlatformResult persist();
    [[nodiscard]] bool dirty() const;
    [[nodiscard]] std::uint64_t writes() const;
    [[nodiscard]] std::uint64_t bytes_written() const;
    [[nodiscard]] const jage::platform::WriteBudget& budget() const;
private:
    struct Backend;
    struct Queue;
    struct WriterView {};
    Storage(WriterView, std::shared_ptr<Backend> backend);
    std::shared_ptr<Backend> impl_;
    std::shared_ptr<Queue> queue_;
};

class KeyValueStore {
public:
    explicit KeyValueStore(Storage& storage, std::string container = "keyvalue");
    PlatformResult load();
    PlatformResult save(bool automatic = false);
    PlatformResult erase();
    [[nodiscard]] bool dirty() const { return dirty_; }
    [[nodiscard]] bool stale() const;
    [[nodiscard]] bool read_only() const { return read_only_; }
    [[nodiscard]] const jage::core::json::Value* get(std::string_view key) const;
    bool set(std::string_view key, jage::core::json::Value value);
    bool remove(std::string_view key);
private:
    Storage storage_;
    std::string container_, user_;
    jage::core::json::Value values_;
    bool dirty_ = false, read_only_ = false, recovered_ = false;
};
}  // namespace jage::framework
JAGE_FP_STRICT_END
