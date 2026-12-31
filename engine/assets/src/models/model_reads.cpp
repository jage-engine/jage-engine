#include "jage/assets/model_reads.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <utility>

#include "jage/core/frame_thread.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {
// What a file was when it was read: another one, or the same name written again, is read anew.
struct ModelStamp {
    platform::FileIdentity disk;
    std::uint64_t size = 0, mount = 0;
    std::int64_t modified_ns = 0;
    core::Sha256 content;
    std::uint32_t importer_version = 0;
    bool operator==(const ModelStamp&) const = default;
};
struct ModelSlot {
    std::mutex reading;  // one reads, the others wait for what it made
    ModelStamp stamp;
    std::weak_ptr<const ParsedModel> model;
};
struct ModelSlots {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<ModelSlot>, std::less<>> files;
};
ModelSlots& slots() {
    static auto* s = new ModelSlots();
    return *s;
}
std::atomic<std::uint64_t> g_files_read{0};
constinit thread_local KeepModels* t_keep = nullptr;

std::shared_ptr<ModelSlot> slot_of(const std::string& file) {
    ModelSlots& s = slots();
    const std::lock_guard lock(s.mutex);
    if (const auto it = s.files.find(file); it != s.files.end()) return it->second;
    std::erase_if(s.files, [](const auto& f) {
        if (f.second.use_count() != 1) return false;
        const std::unique_lock left(f.second->reading, std::try_to_lock);  // orders what its last reader wrote; the count alone does not
        return left.owns_lock() && f.second->model.expired();
    });
    return s.files.emplace(file, std::make_shared<ModelSlot>()).first->second;
}

ModelStamp stamp_of(const std::string& file, const AssetRecord& record) {
    ModelStamp s;
    platform::FileInfo info;
    if (platform::stat(file, info)) { s.size = info.size; s.modified_ns = info.modified_ns; }
    if (!platform::file_identity(file, s.disk)) s.disk = {};
    s.mount = platform::mount_revision(file);
    s.content = record.content_hash;
    s.importer_version = record.importer_version;
    return s;
}

std::shared_ptr<const ParsedModel> parse(const std::string& file, ModelStamp& stamp) {
    std::vector<std::uint8_t> bytes;
    platform::FileIdentity id;
    if (platform::read_file_identity(file, std::numeric_limits<std::uint64_t>::max(), bytes, id)) stamp.disk = id;
    else if (!platform::read_file(file, bytes)) return nullptr;
    g_files_read.fetch_add(1, std::memory_order_relaxed);
    auto out = std::make_shared<ParsedModel>();
    if (!deserialize_model(bytes, out->model)) return nullptr;
    out->hash = core::sha256(bytes);  // what the import made, deterministic, whatever its history
    out->bytes = bytes.size();
    return out;
}
}  // namespace

std::shared_ptr<const ParsedModel> read_model(const AssetRecord& record, std::string& error) {
    if (record.intermediate_files.empty()) { error = "model " + record.path + " did not import"; return nullptr; }
    const std::string file = platform::join(record.intermediate_dir, record.intermediate_files[0]);
    const std::shared_ptr<ModelSlot> slot = slot_of(file);
    std::shared_ptr<const ParsedModel> model;
    {
        std::unique_lock reading(slot->reading, std::try_to_lock);
        if (!reading.owns_lock()) {
            const core::LoadWait held("a model file another thread reads", record.path);
            reading.lock();
        }
        ModelStamp now = stamp_of(file, record);
        model = slot->model.lock();
        if (model == nullptr || slot->stamp != now) {
            model = parse(file, now);
            slot->stamp = now;
            slot->model = model;
        }
    }
    if (model == nullptr) { error = "model intermediate unreadable: " + record.path; return nullptr; }
    if (t_keep != nullptr) {
        t_keep->last_ = model;
        t_keep->kept_.keep(record, model);
    }
    return model;
}

std::uint64_t model_files_read() noexcept { return g_files_read.load(std::memory_order_relaxed); }

namespace {
[[nodiscard]] bool loaded_from_model(const SubAsset& s) { return s.name.starts_with("mesh:") || s.name.starts_with("material:"); }
// One load of a model has no next one.
[[nodiscard]] bool shared_model(const AssetRecord& record) { return std::ranges::count_if(record.subassets, loaded_from_model) >= 2; }
[[nodiscard]] std::uint64_t file_bytes(const AssetRecord& record) {
    platform::FileInfo info;
    return !record.intermediate_files.empty() && platform::stat(platform::join(record.intermediate_dir, record.intermediate_files[0]), info) ? info.size : 0;
}
}  // namespace

KeptModels::KeptModels() : room_([](std::uint64_t bytes) { return bytes <= platform::free_memory_bytes().value_or(bytes); }) {}

void KeptModels::keep(const AssetRecord& record, std::shared_ptr<const ParsedModel> model) {
    if (model == nullptr || !shared_model(record)) return;
    Models over;  // freed after the lock
    const std::lock_guard lock(mutex_);
    if (const auto it = std::ranges::find(held_, model, &Held::model); it != held_.end()) {
        std::rotate(it, it + 1, held_.end());
        return;
    }
    Held h;
    h.model = std::move(model);
    h.record = record.id.value;
    h.assets.push_back(record.id.value);
    for (const SubAsset& s : record.subassets) if (loaded_from_model(s)) h.assets.push_back(s.id.value);
    std::ranges::sort(h.assets);
    held_.push_back(std::move(h));
    while (held_.size() > 1 && !room_(held_bytes())) {
        over.push_back(std::move(held_.front().model));
        held_.erase(held_.begin());
    }
    count_.store(held_.size(), std::memory_order_release);
}

const KeptModels::Held* KeptModels::held_of(std::uint64_t asset) const {
    const auto it = std::ranges::find_if(held_, [&](const Held& h) { return std::ranges::binary_search(h.assets, asset); });
    return it != held_.end() ? &*it : nullptr;
}

std::uint64_t KeptModels::held_bytes() const {
    std::uint64_t bytes = 0;
    for (const Held& h : held_) bytes += h.model->bytes;
    for (const auto& [record, size] : expected_) if (std::ranges::find(held_, record, &Held::record) == held_.end()) bytes += size;
    return bytes;
}

bool KeptModels::fits_locked(const AssetRecord& record, std::uint64_t bytes) const {
    if ((held_.empty() && expected_.empty()) || expected_.contains(record.id.value) || std::ranges::find(held_, record.id.value, &Held::record) != held_.end()) return true;
    return room_(held_bytes() + bytes);
}

bool KeptModels::fits(const AssetRecord& record) {
    if (!shared_model(record)) return true;
    const std::uint64_t bytes = file_bytes(record);
    const std::lock_guard lock(mutex_);
    return fits_locked(record, bytes);
}

bool KeptModels::expect_if_fits(const AssetRecord& record) {
    if (!shared_model(record)) return true;
    const std::uint64_t bytes = file_bytes(record);
    const std::lock_guard lock(mutex_);
    if (!fits_locked(record, bytes)) return false;
    if (std::ranges::find(held_, record.id.value, &Held::record) == held_.end()) expected_.emplace(record.id.value, bytes);
    return true;
}

void KeptModels::expect(const AssetRecord& record) {
    if (!shared_model(record)) return;
    const std::uint64_t bytes = file_bytes(record);
    const std::lock_guard lock(mutex_);
    expected_.emplace(record.id.value, bytes);
}

void KeptModels::arrived(std::uint64_t record) {
    const std::lock_guard lock(mutex_);
    expected_.erase(record);
}

bool KeptModels::holds(std::uint64_t asset) {
    const std::lock_guard lock(mutex_);
    return held_of(asset) != nullptr;
}

std::shared_ptr<const ParsedModel> KeptModels::model_of(std::uint64_t asset) {
    const std::lock_guard lock(mutex_);
    const Held* h = held_of(asset);
    return h != nullptr ? h->model : nullptr;
}

std::vector<std::uint64_t> KeptModels::assets() {
    std::vector<std::uint64_t> out;
    const std::lock_guard lock(mutex_);
    for (const Held& h : held_) out.insert(out.end(), h.assets.begin(), h.assets.end());
    return out;
}

KeptModels::Models KeptModels::take_unwanted(const std::function<bool(std::uint64_t asset)>& wanted) {
    Models out;
    const std::lock_guard lock(mutex_);
    std::erase_if(held_, [&](Held& h) {
        for (std::size_t i = 0; i < h.assets.size(); ++i) {
            const std::size_t at = (h.at + i) % h.assets.size();
            if (wanted(h.assets[at])) { h.at = at; return false; }
        }
        out.push_back(std::move(h.model));
        return true;
    });
    count_.store(held_.size(), std::memory_order_release);
    return out;
}

KeptModels::Models KeptModels::take_all() {
    return take_unwanted([](std::uint64_t) { return false; });
}

KeepModels::KeepModels() : kept_(own_), outermost_(t_keep == nullptr) {
    if (outermost_) t_keep = this;
}
KeepModels::KeepModels(KeptModels& kept) : kept_(kept), outermost_(t_keep == nullptr) {
    if (outermost_) t_keep = this;
}
KeepModels::~KeepModels() {
    if (outermost_) t_keep = nullptr;
}

}  // namespace jage::assets
