// The APK's assets as a read-only tree at /android_asset, through the activity's AAssetManager (manual 04, "Android").
#include <android/asset_manager.h>
#include <android_native_app_glue.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#include "android_internal.hpp"
#include "android_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform::android {
namespace {

constexpr std::int64_t kMaxIndexBytes = 64ll << 20;

struct Asset {
    AAsset* a = nullptr;
    explicit Asset(AAsset* asset) : a(asset) {}
    ~Asset() { if (a != nullptr) AAsset_close(a); }
    Asset(const Asset&) = delete;
    Asset& operator=(const Asset&) = delete;
};

bool read_asset(AAssetManager* manager, const std::string& path, std::int64_t limit, std::vector<std::uint8_t>& out) {
    const Asset asset(AAssetManager_open(manager, path.c_str(), AASSET_MODE_BUFFER));
    if (asset.a == nullptr) return false;
    const std::int64_t length = AAsset_getLength64(asset.a);
    if (length < 0 || length > limit) return false;
    out.resize(static_cast<std::size_t>(length));
    std::size_t done = 0;
    while (done < out.size()) {
        const int n = AAsset_read(asset.a, out.data() + done, out.size() - done);
        if (n <= 0) { out.clear(); return false; }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

bool asset_size(AAssetManager* manager, const std::string& path, std::uint64_t& size) {
    const Asset asset(AAssetManager_open(manager, path.c_str(), AASSET_MODE_UNKNOWN));
    if (asset.a == nullptr) return false;
    const std::int64_t length = AAsset_getLength64(asset.a);
    size = length > 0 ? static_cast<std::uint64_t>(length) : 0;
    return true;
}

class ApkAssets final : public MountedTree {
public:
    ApkAssets(AAssetManager* manager, AssetIndex index, bool indexed) : manager_(manager), index_(std::move(index)), indexed_(indexed) {}

    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        if (relative.empty()) return false;
        return read_asset(manager_, std::string(relative), std::numeric_limits<std::int64_t>::max(), out);
    }

    // a stored asset is the APK's bytes mapped in place; a deflated one has no such view and is read as a copy
    bool map(std::string_view relative, std::span<const std::uint8_t>& bytes, std::shared_ptr<const void>& keep) const override {
        if (relative.empty()) return false;
        AAsset* raw = AAssetManager_open(manager_, std::string(relative).c_str(), AASSET_MODE_UNKNOWN);
        if (raw == nullptr) return false;
        const std::shared_ptr<AAsset> asset(raw, &AAsset_close);
        const std::int64_t length = AAsset_getLength64(raw);
        if (length < 0) return false;
        // only a stored asset has a file range; asking a deflated one for its buffer would inflate it here and again in the read
        off64_t start = 0, range = 0;
        const int fd = length > 0 ? AAsset_openFileDescriptor64(raw, &start, &range) : -1;
        if (fd >= 0) ::close(fd);
        if (length > 0 && fd < 0) return false;
        const void* data = length > 0 ? AAsset_getBuffer(raw) : nullptr;
        if (length > 0 && (data == nullptr || AAsset_isAllocated(raw) != 0)) return false;
        bytes = std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(data), static_cast<std::size_t>(length));
        keep = asset;
        return true;
    }

    // every span map() answers is a mapping of the APK
    void unload(std::span<const std::uint8_t> bytes) const noexcept override { detail::unload_pages(bytes); }
    void read_ahead(std::span<const std::uint8_t> bytes) const noexcept override { detail::read_ahead_pages(bytes); }

    bool stat(std::string_view relative, FileInfo& out) const override {
        out = FileInfo{};
        if (relative.empty() || (indexed_ && index_.has_directory(relative))) { out.directory = true; return true; }
        if (asset_size(manager_, std::string(relative), out.size)) return true;
        if (indexed_) return false;
        // without an index a directory is known by the files in it
        AAssetDir* dir = AAssetManager_openDir(manager_, std::string(relative).c_str());
        if (dir == nullptr) return false;
        const bool has_files = AAssetDir_getNextFileName(dir) != nullptr;
        AAssetDir_close(dir);
        out.directory = has_files;
        return has_files;
    }

    bool list(std::string_view relative, std::vector<FileInfo>& out) const override {
        out.clear();
        if (indexed_) {
            if (!index_.list(relative, out)) return false;
        } else {
            AAssetDir* dir = AAssetManager_openDir(manager_, std::string(relative).c_str());
            if (dir == nullptr) return false;
            for (const char* name = AAssetDir_getNextFileName(dir); name != nullptr; name = AAssetDir_getNextFileName(dir)) {
                FileInfo info;
                info.name = name;
                out.push_back(std::move(info));
            }
            AAssetDir_close(dir);
            std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name < b.name; });
        }
        for (FileInfo& f : out)
            if (!f.directory) (void)asset_size(manager_, relative.empty() ? f.name : std::string(relative) + "/" + f.name, f.size);
        return true;
    }

private:
    AAssetManager* manager_;
    AssetIndex index_;
    bool indexed_;
};

}  // namespace

bool mount_assets(std::string& error) {
    android_app* a = app();
    if (a == nullptr || a->activity == nullptr || a->activity->assetManager == nullptr) { error = "no activity with an asset manager"; return false; }
    AAssetManager* manager = a->activity->assetManager;
    AssetIndex index;
    std::vector<std::uint8_t> bytes;
    bool indexed = false;
    if (read_asset(manager, kAssetIndex, kMaxIndexBytes, bytes)) {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (!index.parse(text, error)) return false;
        indexed = true;
    } else {
        core::emit(core::Severity::Info, "platform", std::string("the APK has no assets/") + kAssetIndex + ": folders are known by their files, listings hold files only");
    }
    mount(kAssetRoot, std::make_shared<ApkAssets>(manager, std::move(index), indexed));
    return true;
}

}  // namespace jage::platform::android
