#include "jage/framework/storage.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

#if defined(__EMSCRIPTEN__)
#include "jage/platform/web.hpp"
#endif
#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace jage::framework {
namespace {
using R = PlatformResult;
using K = StorageKind;
namespace p = jage::platform;
constexpr std::size_t max_archive = 512u << 20;
constexpr std::size_t play_limit = 3000000;
constexpr std::string_view hex = "0123456789abcdef";
constexpr std::string_view extension = ".jage";

struct Blob {
    Bytes value;
    std::optional<Bytes> backup;
    bool damaged = false;
};
struct Archive {
    std::int64_t time = 0;
    StorageMetadata metadata;
    std::map<std::string, Blob> blobs;
};

struct Writer {
    Bytes data;
    void number(std::uint64_t value) {
        for (int i = 0; i < 8; ++i) data.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
    template<class T> void field(const T& value) {
        number(value.size());
        data.insert(data.end(), value.begin(), value.end());
    }
};

Bytes encode(const Archive& archive) {
    Writer out{{'J','A','G','E',1}};
    out.number(static_cast<std::uint64_t>(archive.time));
    out.number(archive.metadata.values.size());
    for (const auto& [key, value] : archive.metadata.values) { out.field(key); out.field(value); }
    out.field(archive.metadata.icon);
    out.number(archive.blobs.size());
    const auto describe = [&](const Bytes& bytes) {
        out.number(bytes.size());
        out.number(jage::core::xxh64(bytes.data(), bytes.size()));
    };
    for (const auto& [name, blob] : archive.blobs) {
        out.field(name);
        describe(blob.value);
        out.number(blob.backup.has_value());
        if (blob.backup) describe(*blob.backup);
    }
    out.number(jage::core::xxh64(out.data.data(), out.data.size()));
    for (const auto& [name, blob] : archive.blobs) {
        out.data.insert(out.data.end(), blob.value.begin(), blob.value.end());
        if (blob.backup) out.data.insert(out.data.end(), blob.backup->begin(), blob.backup->end());
    }
    return std::move(out.data);
}

struct Reader {
    std::span<const std::uint8_t> data;
    bool valid = true;
    std::uint64_t number() {
        if (data.size() < 8) { valid = false; return 0; }
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i) value |= static_cast<std::uint64_t>(data[static_cast<std::size_t>(i)]) << (8 * i);
        data = data.subspan(8);
        return value;
    }
    template<class T> bool field(T& value) {
        const auto size = number();
        if (!valid || size > data.size()) return false;
        const auto bytes = data.first(static_cast<std::size_t>(size));
        value.assign(bytes.begin(), bytes.end());
        data = data.subspan(bytes.size());
        return true;
    }
};

bool decode(std::span<const std::uint8_t> data, Archive& archive) {
    constexpr std::array<std::uint8_t, 5> magic{'J','A','G','E',1};
    if (data.size() < 13 || data.size() > max_archive || !std::ranges::equal(data.first(5), magic)) return false;
    Reader r{data.subspan(5)};
    archive.time = static_cast<std::int64_t>(r.number());
    const auto fields = r.number();
    if (fields > 65536) return false;
    for (std::uint64_t i = 0; i < fields; ++i) {
        std::string key, value;
        if (!r.field(key) || !r.field(value) || !archive.metadata.values.emplace(std::move(key), std::move(value)).second) return false;
    }
    if (!r.field(archive.metadata.icon)) return false;
    const auto count = r.number();
    if (count > 65536) return false;
    struct Payload {
        Blob& blob;
        bool backup;
        std::uint64_t size, digest;
    };
    std::vector<Payload> payloads;
    for (std::uint64_t i = 0; i < count; ++i) {
        std::string name;
        if (!r.field(name) || !storage_name(name)) return false;
        auto [it, added] = archive.blobs.try_emplace(std::move(name));
        if (!added) return false;
        payloads.push_back({it->second, false, r.number(), r.number()});
        const auto backup = r.number();
        if (!r.valid || backup > 1) return false;
        if (backup) payloads.push_back({it->second, true, r.number(), r.number()});
    }
    const auto header = data.size() - r.data.size();
    if (r.number() != jage::core::xxh64(data.data(), header) || !r.valid) return false;
    for (const auto& part : payloads) {
        if (part.size > r.data.size()) return false;
        const auto bytes = r.data.first(static_cast<std::size_t>(part.size));
        r.data = r.data.subspan(bytes.size());
        if (jage::core::xxh64(bytes.data(), bytes.size()) != part.digest) {
            if (!part.backup) part.blob.damaged = true;
            continue;
        }
        auto& value = part.backup ? part.blob.backup.emplace() : part.blob.value;
        value.assign(bytes.begin(), bytes.end());
    }
    return r.valid && r.data.empty();
}

bool remote_kind(K kind) { return kind == K::Steam || kind == K::ICloud || kind == K::PlayGames; }
std::string prefix(K kind) { return kind == K::Steam ? "jage/" : kind == K::PlayGames ? "jage_" : ""; }
std::string key(K kind, std::string_view container) {
    return prefix(kind) + std::string(container) + (kind == K::PlayGames ? "" : ".jage");
}

struct Lease {
    std::shared_ptr<std::set<std::string>> open;
    std::string name;
    p::FileLock lock;
    Lease(const std::shared_ptr<std::set<std::string>>& slots, std::string id) : open(slots), name(std::move(id)) { if (open) open->insert(name); }
    ~Lease() { if (open) open->erase(name); }
};
}  // namespace

std::int64_t StorageSpace::available() const {
    if (quota < 0) return free;
    const auto remaining = std::max<std::int64_t>(0, quota - used);
    return free < 0 ? remaining : std::min(free, remaining);
}

bool storage_name(std::string_view name) {
    constexpr auto letters = "abcdefghijklmnopqrstuvwxyz0123456789";
    if (name.empty() || name.size() > 64 || name.find_first_of(letters) != 0 || name.back() == '.' ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != name.npos) return false;
    const auto stem = name.substr(0, name.find('.'));
    if (stem == "con" || stem == "nul" || stem == "prn" || stem == "aux") return false;
    return !(stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' && stem[3] <= '9');
}

std::string storage_user(std::string_view account, std::size_t limit) {
    if (account.empty() || limit < 18 || limit > 64) return {};
    if (account.size() > (limit - 2) / 2) return "h-" + jage::core::sha256(account).hex().substr(0, limit - 2);
    std::string result = "p-";
    for (char c : account) {
        const auto byte = static_cast<unsigned char>(c);
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

std::string decode_storage_user(std::string_view id) {
    if (!id.starts_with("p-") || id.size() > 64 || id.size() % 2) return {};
    std::string result;
    for (std::size_t i = 2; i < id.size(); i += 2) {
        const auto high = hex.find(id[i]), low = hex.find(id[i + 1]);
        if (high == hex.npos || low == hex.npos) return {};
        result += static_cast<char>(high * 16 + low);
    }
    return result;
}

#if !defined(__APPLE__)
CloudGateway icloud_documents(std::string) { return {}; }
#endif

StorageKind local_storage_kind() {
    if (p::adapter().platform == p::PlatformId::Android) return K::Android;
    if (p::adapter().platform == p::PlatformId::Web) return K::Web;
    return K::Desktop;
}

struct Storage::Backend {
    std::string root;
    K kind;
    CloudGateway cloud;
    jage::platform::WriteBudget budget;
    std::mutex meter;
    jage::platform::WriteMeter window, minute;
    struct Snapshot {
        std::map<std::string, std::int64_t> times;
        std::set<std::string> conflicts;
        bool complete = false;
    };
    std::map<std::string, Snapshot> observed;
    std::atomic<bool> dirty{false};
    bool folders_synced = false;
    Backend(std::string path, K type, CloudGateway gateway, jage::platform::WriteBudget limit)
        : root(std::move(path)), kind(type), cloud(std::move(gateway)), budget(limit), window(limit),
          minute([&] { limit.window_seconds = 60; return limit; }()) {}

    bool local(std::string_view user) const { return user == "local" && kind != K::Steam; }
    std::string primary() const {
        if (!remote_kind(kind)) return "local";
        const auto id = cloud.account ? cloud.account() : "";
        if (id.empty() || id == "0") return kind == K::Steam ? "" : "local";
        return storage_user(id);
    }
    bool signed_in(std::string_view user) const { return !user.empty() && (local(user) || user == primary()); }
    std::string folder() const { return p::join(root, "local"); }
    std::string file(std::string_view name) const { return p::join(folder(), key(K::Desktop, name)); }
    R load(std::string_view user, std::string_view name, Archive& archive, Version version = Version::Local) const {
        if (!storage_name(name)) return R::InvalidName;
        if (!signed_in(user)) return R::SignedOut;
        const bool remote = version == Version::Remote;
        if (remote && local(user)) return R::NotSupported;
        Bytes bytes;
        if (local(user)) {
            if (!p::exists(file(name))) return R::NotFound;
            if (!p::read_file_below(root, "local/" + key(K::Desktop, name), max_archive, bytes)) return R::IoFailure;
        } else {
            if (!cloud.read) return R::NotSupported;
            const auto result = cloud.read(key(kind, name), remote, bytes);
            if (!signed_in(user)) return R::SignedOut;
            if (result != R::Ok) return result;
        }
        return decode(bytes, archive) ? R::Ok : R::Corrupt;
    }

    R lock(std::string_view user, std::string_view name, std::shared_ptr<Lease>& lease,
           const std::shared_ptr<std::set<std::string>>& open) {
        if (!storage_name(name)) return R::InvalidName;
        if (!signed_in(user)) return R::SignedOut;
        const auto id = std::string(user) + "/" + std::string(name);
        if (open && open->contains(id)) return R::Busy;
        lease = std::make_shared<Lease>(open, id);
        if (!local(user)) return R::Ok;
        if (root.empty() || !p::create_private_directories(root) || !p::create_private_directories(folder())) return R::IoFailure;
        if (kind == K::Web) return R::Ok;
        if (!folders_synced) {
            const auto parent = p::parent_path(root);
            if (!p::sync_directory(root) || (!parent.empty() && !p::sync_directory(parent))) return R::IoFailure;
            // a short name or a link above it: the writes below take the folder's own name
            if (auto real = p::resolved_path(root); !real.empty()) root = std::move(real);
            folders_synced = true;
        }
        bool busy = false;
        if (!lease->lock.acquire(p::join(root, std::string(name) + ".lock"), &busy)) return busy ? R::Busy : R::IoFailure;
        return R::Ok;
    }

    R persist(const std::function<bool()>& flush) {
        if (!dirty) return R::Ok;
        if (kind == K::Web ? !flush || !flush() : !p::sync_directory(folder())) return R::NotPersisted;
        dirty = false;
        return R::Ok;
    }

    R publish(std::string_view user, std::string_view name, Archive* archive, bool merge,
              bool automatic, std::uint32_t changes, const std::function<bool()>& flush) {
        JAGE_PROFILE_ZONE("framework.storage.commit", "framework");
        if (!signed_in(user)) return R::SignedOut;
        Bytes data;
        if (archive) {
            if (archive->blobs.size() > 65536 || archive->metadata.values.size() > 65536) return R::NotEnoughSpace;
            for (const auto& [id, blob] : archive->blobs) if (blob.damaged) return R::Corrupt;
            archive->time = p::wall_ns();
            data = encode(*archive);
            if (!local(user) && kind == K::PlayGames) {
                if (archive->metadata.icon.size() > 800000) return R::NotEnoughSpace;
                if (data.size() > play_limit) {
                    for (auto& [id, blob] : archive->blobs) blob.backup.reset();
                    data = encode(*archive);
                    if (data.size() > play_limit) return R::NotEnoughSpace;
                    jage::core::emit(jage::core::Severity::Warning, "framework", "Saved game size leaves no room for backup data");
                }
            }
            if (data.size() > max_archive || (kind == K::Steam && data.size() > (200u << 20))) return R::NotEnoughSpace;
        }
        const auto now = p::monotonic_ns();
        const auto cost = budget.estimate_writes(changes);
        const auto share = automatic ? budget.automatic_share : 1.0f;
        bool fits;
        {
            std::lock_guard guard(meter);
            fits = window.fits(cost, data.size(), now, share) &&
                   minute.fits(cost, data.size(), now, std::min(share, 10.0f / 11.0f));
            if (!fits && window.writes_in_window(now)) return R::Busy;
        }
        if (!fits) jage::core::emit(jage::core::Severity::Warning, "framework", "Single commit exceeds the storage write budget");
        if (local(user)) {
            std::string error;
            if (archive ? !p::write_file_below(root, "local/" + key(K::Desktop, name), data, error) : !p::remove_file(file(name)))
                return R::IoFailure;
        } else {
            const auto path = key(kind, name);
            if (!signed_in(user)) return R::SignedOut;
            R result = R::NotSupported;
            if (archive && cloud.replace) result = cloud.replace(path, data, archive->metadata, merge);
            if (!archive && cloud.remove) result = cloud.remove(path);
            if (result != R::Ok) return result;
        }
        auto& snapshot = observed[std::string(user)];
        snapshot.conflicts.erase(std::string(name));
        if (archive) snapshot.times[std::string(name)] = archive->time;
        else snapshot.times.erase(std::string(name));
        {
            std::lock_guard guard(meter);
            window.record(cost, data.size(), now);
            minute.record(cost, data.size(), now);
        }
        if (!local(user)) return R::Ok;
        dirty = true;
        return persist(flush);
    }
};

std::optional<PlatformResult> StorageCommit::result() const {
    const int value = status_->load(std::memory_order_acquire);
    if (value < 0) return std::nullopt;
    return static_cast<R>(value);
}

PlatformResult StorageCommit::wait() const {
    status_->wait(-1, std::memory_order_acquire);
    return *result();
}

struct Storage::Queue {
    // The caller owns open transactions and the tail. Only the jobs cross threads.
    std::shared_ptr<std::set<std::string>> open = std::make_shared<std::set<std::string>>();
    std::optional<StorageCommit> last;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    p::ThreadHandle thread;
    bool stop = false;

    ~Queue() {
        if (!thread.joinable) return;
        {
            std::lock_guard lock(mutex);
            stop = true;
        }
        wake.notify_one();
        p::join_thread(thread);
    }

    void run() {
        p::set_current_thread_name("jage-saves");
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return stop || !jobs.empty(); });
                if (jobs.empty()) return;
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            job();
        }
    }

    bool post(std::function<void()> job) {
        if (!thread.joinable && !p::start_thread_with_stack(p::ThreadKind::Work, p::kJobWorkerStackBytes,
                [](void* self) { static_cast<Queue*>(self)->run(); }, this, thread)) return false;
        {
            std::lock_guard lock(mutex);
            jobs.push_back(std::move(job));
        }
        wake.notify_one();
        return true;
    }
};

// The writer shares the archive state without owning or waiting on its own queue.
Storage::Storage(WriterView, std::shared_ptr<Backend> backend) : impl_(std::move(backend)) {}

Storage::Storage(std::string root, K kind, CloudGateway cloud, jage::platform::WriteBudget budget)
    : queue_(std::make_shared<Queue>()) {
    if (root.empty()) {
        const auto base = p::persistent_data_path();
        if (!base.empty()) {
            if (p::bundle_has_storage_attributes()) (void)p::apply_bundle_storage_attributes(base, p::temporary_cache_path());
            root = p::join(base, "jage-storage");
        }
    }
#if defined(__EMSCRIPTEN__)
    if (kind == K::Web) persist_files = [] { return p::web::flush_persistent(10.0); };
#endif
    impl_ = std::make_shared<Backend>(std::move(root), kind, std::move(cloud), budget);
}

bool Storage::supports_background_commits(std::string_view user) const {
    return impl_->local(user) || impl_->cloud.background_commits;
}

bool Storage::pending() const { return queue_ && queue_->last && !queue_->last->result(); }
void Storage::drain() const {
    if (pending()) queue_->last->wait();
}

StorageCommit Storage::commit_async(std::string user, std::string name, StorageBatch batch, bool create, bool merge, bool automatic) {
    JAGE_PROFILE_ZONE("framework.storage.submit", "framework");
    StorageCommit request;
    const auto fail = [&](R result) {
        request.status_->store(static_cast<int>(result), std::memory_order_release);
        return request;
    };
    if (!storage_name(name)) return fail(R::InvalidName);
    if (!signed_in(user)) return fail(R::SignedOut);
    if (!supports_background_commits(user)) return fail(R::NotSupported);
    if (queue_->open->contains(user + "/" + name)) return fail(R::Busy);
    auto work = [backend = impl_, flush = persist_files, marks = p::CallMarks::current(), status = request.status_,
                 user = std::move(user), name = std::move(name), batch = std::move(batch), create, merge, automatic]() mutable {
        const p::CallMarksScope scope(marks);
        Storage writer(WriterView{}, std::move(backend));
        writer.persist_files = std::move(flush);
        StorageTransaction tx;
        auto result = writer.begin(user, name, tx, create, merge);
        if (result == R::Ok) {
            static_cast<StorageBatch&>(tx) = std::move(batch);
            result = tx.commit(automatic);
        }
        status->store(static_cast<int>(result), std::memory_order_release);
        status->notify_all();
    };
    if (!queue_->post(std::move(work))) return fail(R::IoFailure);
    queue_->last = request;
    return request;
}
StorageKind Storage::kind() const { return impl_->kind; }
std::string Storage::primary() const { return impl_->primary(); }
std::vector<std::string> Storage::users() const {
    std::vector<std::string> result;
    auto first = primary();
    if (!first.empty()) result.push_back(first);
    if (first != "local" && impl_->local("local")) result.emplace_back("local");
    return result;
}
StorageCapabilities Storage::capabilities(std::string_view user) const {
    const bool remote = remote_kind(kind()) && !impl_->local(user);
    const auto limit = !remote ? max_archive : kind() == K::PlayGames ? play_limit - 8192 :
                       kind() == K::Steam ? 200u << 20 : max_archive;
    return {remote, remote, kind() == K::Web, limit};
}

PlatformResult Storage::sync(std::string_view user, SyncState& result) {
    drain();
    auto backend = impl_;
    result = state(user);
    if (!signed_in(user)) return R::SignedOut;
    if (result == SyncState::Offline || result == SyncState::Syncing) return R::Ok;
    std::vector<std::string> names;
    const auto status = list(user, names);
    if (status != R::Ok) return status;
    auto& old = backend->observed[std::string(user)];
    Backend::Snapshot next;
    std::vector<std::string> conflicts, changed;
    for (const auto& name : names) {
        const auto current = state(user, name);
        if (current == SyncState::Conflict) {
            next.conflicts.insert(name);
            if (!old.conflicts.contains(name)) conflicts.push_back(name);
            if (old.times.contains(name)) next.times[name] = old.times.at(name);
            result = current;
            continue;
        }
        if (current == SyncState::Syncing || current == SyncState::Offline) {
            result = current;
            return R::Ok;
        }
        Archive archive;
        const auto read = backend->load(user, name, archive);
        if (read == R::NotFound) continue;
        if (read != R::Ok) return read;
        const auto it = old.times.find(name);
        if (it == old.times.end() ? old.complete : it->second != archive.time) changed.push_back(name);
        next.times[name] = archive.time;
    }
    if (!signed_in(user)) return R::SignedOut;
    for (const auto& [name, time] : old.times) if (!next.times.contains(name)) changed.push_back(name);
    next.complete = true;
    old = std::move(next);
    for (const auto& name : conflicts) if (conflict_detected) conflict_detected(user, name);
    for (const auto& name : changed) if (external_change) external_change(user, name);
    return R::Ok;
}

bool Storage::signed_in(std::string_view user) const { return impl_->signed_in(user); }
SyncState Storage::state(std::string_view user, std::string_view container) const {
    if (!signed_in(user)) return SyncState::Offline;
    if (impl_->local(user)) return SyncState::LocalOnly;
    if (!impl_->cloud.state) return SyncState::Offline;
    return impl_->cloud.state(container.empty() ? "" : key(kind(), container));
}
StorageSpace Storage::space(std::string_view user) const {
    drain();
    if (!signed_in(user)) return {};
    if (!impl_->local(user)) return impl_->cloud.space ? impl_->cloud.space() : StorageSpace{};
    StorageSpace result;
    std::vector<p::FileInfo> files;
    if (p::list_directory(impl_->folder(), files))
        for (const auto& file : files)
            if (!file.link && !file.directory && file.name.ends_with(extension)) result.used += static_cast<std::int64_t>(file.size);
    return result;
}

PlatformResult Storage::list(std::string_view user, std::vector<std::string>& names) const {
    drain();
    names.clear();
    if (!signed_in(user)) return R::SignedOut;
    std::vector<std::string> paths;
    const bool local = impl_->local(user);
    if (local) {
        if (!p::exists(impl_->folder())) return R::Ok;
        std::vector<p::FileInfo> entries;
        if (!p::list_directory_beneath(impl_->folder(), impl_->root, entries)) return R::IoFailure;
        for (auto& f : entries) if (!f.directory && !f.link) paths.push_back(std::move(f.name));
    } else {
        if (!impl_->cloud.list) return R::NotSupported;
        const auto result = impl_->cloud.list(paths);
        if (!signed_in(user)) return R::SignedOut;
        if (result != R::Ok) return result;
    }
    const auto start = local ? "" : prefix(kind());
    const auto end = !local && kind() == K::PlayGames ? std::string_view{} : extension;
    for (const auto& name : paths) {
        if (!name.starts_with(start) || !name.ends_with(end) || name.size() <= start.size() + end.size()) continue;
        auto id = name.substr(start.size(), name.size() - start.size() - end.size());
        if (storage_name(id)) names.push_back(std::move(id));
    }
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return R::Ok;
}

PlatformResult Storage::info(std::string_view user, std::string_view name, StorageInfo& out, Version version) const {
    drain();
    Archive archive;
    const auto result = impl_->load(user, name, archive, version);
    if (result != R::Ok) return result;
    out = {};
    out.metadata = std::move(archive.metadata);
    out.modified_ns = archive.time;
    for (const auto& [id, blob] : archive.blobs) {
        if (blob.damaged) return R::Corrupt;
        out.size += blob.value.size();
        out.blobs[id] = blob.value.size();
    }
    return R::Ok;
}

PlatformResult Storage::read(std::string_view user, std::string_view name, std::string_view blob, Bytes& out, Version version) const {
    drain();
    out.clear();
    if (!storage_name(blob)) return R::InvalidName;
    Archive archive;
    const auto result = impl_->load(user, name, archive, version);
    if (result != R::Ok) return result;
    const auto it = archive.blobs.find(std::string(blob));
    if (it == archive.blobs.end()) return R::NotFound;
    if (version == Version::Backup) {
        if (!it->second.backup) return R::NotFound;
        out = std::move(*it->second.backup);
    } else {
        if (it->second.damaged) return R::Corrupt;
        out = std::move(it->second.value);
    }
    return R::Ok;
}

StorageTransaction::~StorageTransaction() = default;
void StorageTransaction::cancel() {
    apply_ = {};
    changes.clear();
    metadata.reset();
    expected_bytes.reset();
    preserve_backup_ = false;
}
PlatformResult StorageTransaction::commit(bool automatic) {
    if (!apply_) return R::Closed;
    const auto result = apply_(automatic);
    cancel();
    return result;
}

PlatformResult Storage::begin(std::string_view user, std::string_view name, StorageTransaction& tx, bool create, bool merge) {
    if (!tx.closed()) return R::Busy;
    drain();
    std::shared_ptr<Lease> lease;
    auto result = impl_->lock(user, name, lease, queue_ ? queue_->open : nullptr);
    if (result != R::Ok) return result;
    if (merge && impl_->local(user)) return R::NotSupported;
    if ((state(user, name) == SyncState::Conflict) != merge) return merge ? R::NotFound : R::Conflict;
    Archive original;
    result = impl_->load(user, name, original);
    if (result != R::Ok && !(create && result == R::NotFound)) return result;
    tx.apply_ = [lease, queue = queue_, backend = impl_, flush = persist_files, &tx, user = std::string(user), name = std::string(name),
                 archive = std::move(original), merge](bool automatic) mutable {
        if (queue && queue->last) queue->last->wait();
        if (!backend->signed_in(user)) return R::SignedOut;
        if (backend->cloud.state && !backend->local(user) &&
            (backend->cloud.state(key(backend->kind, name)) == SyncState::Conflict) != merge) return merge ? R::NotFound : R::Conflict;
        if (merge) std::erase_if(archive.blobs, [&](const auto& pair) { return !tx.changes.contains(pair.first); });
        std::uint32_t count = 0;
        for (auto& [id, data] : tx.changes) {
            if (!storage_name(id)) return R::InvalidName;
            if (!data) { count += static_cast<std::uint32_t>(archive.blobs.erase(id)); continue; }
            auto [it, added] = archive.blobs.try_emplace(id);
            if (!added && !it->second.damaged && !tx.preserve_backup_) it->second.backup = std::move(it->second.value);
            it->second.damaged = false;
            it->second.value = std::move(*data);
            ++count;
        }
        if (!merge && !count && !tx.metadata) return R::Ok;
        if (tx.metadata) archive.metadata = std::move(*tx.metadata);
        std::uint64_t total = 0;
        for (const auto& [id, blob] : archive.blobs) total += blob.value.size();
        const auto limit = !backend->local(user) && backend->kind == K::PlayGames ? play_limit - 8192 : max_archive;
        if (total > limit || (tx.expected_bytes && (total > *tx.expected_bytes || *tx.expected_bytes > limit))) return R::NotEnoughSpace;
        return backend->publish(user, name, &archive, merge, automatic, count, flush);
    };
    return R::Ok;
}

PlatformResult Storage::write(std::string_view user, std::string_view name, std::string_view blob, Bytes data, bool automatic) {
    if (!storage_name(blob)) return R::InvalidName;
    StorageTransaction tx;
    const auto result = begin(user, name, tx);
    if (result != R::Ok) return result;
    tx.changes[std::string(blob)] = std::move(data);
    return tx.commit(automatic);
}

PlatformResult Storage::erase(std::string_view user, std::string_view name, std::string_view blob) {
    if (!blob.empty()) {
        StorageTransaction tx;
        const auto result = begin(user, name, tx);
        if (result != R::Ok) return result;
        tx.changes[std::string(blob)] = std::nullopt;
        return tx.commit();
    }
    drain();
    std::shared_ptr<Lease> lease;
    const auto result = impl_->lock(user, name, lease, queue_->open);
    if (result != R::Ok) return result;
    if (state(user, name) == SyncState::Conflict) return R::Conflict;
    if (impl_->local(user) && !p::exists(impl_->file(name))) return R::Ok;
    const auto removed = impl_->publish(user, name, nullptr, false, false, 1, persist_files);
    return removed == R::NotFound ? R::Ok : removed;
}

PlatformResult Storage::resolve(std::string_view user, std::string_view name, Version side) {
    if (impl_->local(user) || side == Version::Backup) return R::NotSupported;
    drain();
    std::shared_ptr<Lease> lease;
    auto result = impl_->lock(user, name, lease, queue_->open);
    if (result != R::Ok) return result;
    if (state(user, name) != SyncState::Conflict) return R::NotFound;
    Archive archive;
    result = impl_->load(user, name, archive, side);
    if (result != R::Ok) return result;
    return impl_->publish(user, name, &archive, true, false, 1, persist_files);
}

PlatformResult Storage::conflicts(std::string_view user, std::vector<std::string>& names) const {
    const auto result = list(user, names);
    if (result == R::Ok) std::erase_if(names, [&](const auto& name) { return state(user, name) != SyncState::Conflict; });
    return result;
}

bool Storage::dirty() const { return impl_->dirty.load(); }
PlatformResult Storage::persist() { drain(); return impl_->persist(persist_files); }
std::uint64_t Storage::writes() const {
    std::lock_guard guard(impl_->meter);
    return impl_->window.writes_in_window(p::monotonic_ns());
}
std::uint64_t Storage::bytes_written() const {
    std::lock_guard guard(impl_->meter);
    return impl_->window.bytes_in_window(p::monotonic_ns());
}
const jage::platform::WriteBudget& Storage::budget() const { return impl_->budget; }

KeyValueStore::KeyValueStore(Storage& storage, std::string container) : storage_(storage), container_(std::move(container)) {}
bool KeyValueStore::stale() const { return user_.empty() || user_ != storage_.primary(); }

PlatformResult KeyValueStore::load() {
    using namespace jage::core::json;
    user_.clear();
    dirty_ = read_only_ = recovered_ = false;
    values_ = Value(Object{});
    const auto user = storage_.primary();
    for (auto side : {Version::Local, Version::Backup}) {
        Bytes data;
        const auto result = storage_.read(user, container_, "keyvalue.json", data, side);
        if (result == R::NotFound && side == Version::Local) { user_ = user; return R::Ok; }
        if (result == R::Corrupt && side == Version::Local) continue;
        if (result != R::Ok) return result == R::NotFound ? R::Corrupt : result;
        Value root;
        ParseError error;
        if (!parse(std::string(data.begin(), data.end()), root, error)) continue;
        const auto* version = root.find("version");
        const auto* values = root.find("values");
        if (!version || version->type() != Type::Int || version->as_int() < 1 || !values || values->type() != Type::Object) continue;
        values_ = *values;
        read_only_ = version->as_int() > 1;
        recovered_ = side == Version::Backup;
        user_ = user;
        return R::Ok;
    }
    return R::Corrupt;
}

PlatformResult KeyValueStore::save(bool automatic) {
    if (stale()) return user_.empty() ? R::Closed : R::SignedOut;
    if (read_only_) return R::NotSupported;
    if (!dirty_) return storage_.persist();
    const auto json = jage::core::json::write_line(jage::core::json::Object{{"version", 1}, {"values", values_}});
    StorageTransaction tx;
    const auto opened = storage_.begin(user_, container_, tx);
    if (opened != R::Ok) return opened;
    tx.changes["keyvalue.json"] = Bytes(json.begin(), json.end());
    tx.preserve_backup_ = recovered_;
    const auto result = tx.commit(automatic);
    if (result == R::Ok || result == R::NotPersisted) dirty_ = recovered_ = false;
    return result;
}

PlatformResult KeyValueStore::erase() {
    if (stale()) return R::Closed;
    if (read_only_) return R::NotSupported;
    const auto result = storage_.erase(user_, container_);
    if (result == R::Ok || result == R::NotPersisted) { dirty_ = recovered_ = false; values_ = jage::core::json::Object{}; }
    return result;
}

const jage::core::json::Value* KeyValueStore::get(std::string_view key) const { return stale() ? nullptr : values_.find(key); }
bool KeyValueStore::set(std::string_view key, jage::core::json::Value value) {
    if (key.empty() || stale() || read_only_) return false;
    values_.set(key, std::move(value));
    dirty_ = true;
    return true;
}
bool KeyValueStore::remove(std::string_view key) {
    if (stale() || read_only_ || !values_.erase(key)) return false;
    dirty_ = true;
    return true;
}
}  // namespace jage::framework
