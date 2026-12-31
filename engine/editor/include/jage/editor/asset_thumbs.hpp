#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/ui/canvas.hpp"

// Pictures of texture, material, model and prefab assets off the frame, kept in cache/thumbnails (manual 14, "Project window").
namespace jage::editor {

class Session;
struct ThumbDbSnapshot;

class AssetThumbs {
public:
    struct Picture { std::uint64_t key = 0; std::uint32_t width = 0, height = 0; std::vector<std::uint8_t> rgba; };
    static constexpr std::size_t kJobs = 4;                             // jobs running at once
    static constexpr std::uint64_t kMemory = std::uint64_t{96} << 20;  // pixels kept, the longest unseen go first

    // `wait`: resolve renders or decodes at once, for a picture of a headless editor; else the pixels come with a later frame.
    AssetThumbs(Session& session, bool wait) : session_(session), wait_(wait) {}
    ~AssetThumbs();
    AssetThumbs(const AssetThumbs&) = delete;
    AssetThumbs& operator=(const AssetThumbs&) = delete;
    // The texture of the asset (or "prefab:<path>") within `size` x `size` pixels; false until it is there, the older picture while a changed one updates.
    [[nodiscard]] bool resolve(std::string_view path, std::uint32_t size, ui::TextureRef& out, bool magnify = false);
    // Once a frame: takes what the jobs finished and starts the newest wishes; true when a picture came.
    bool pump();
    [[nodiscard]] std::vector<Picture> take_pictures();
    [[nodiscard]] std::vector<std::uint64_t> take_dropped();  // keys whose texture may go
    [[nodiscard]] bool busy() const noexcept { return running_ > 0 || !wishes_.empty(); }

private:
    struct Entry {
        ui::TextureRef ref;
        core::Sha256 hash;            // content hash (textures) or composite dependency hash (models, materials, prefabs)
        bool has_hash = false;
        std::uint64_t seen = 0;       // the last pump it was painted before
        std::uint64_t bytes = 0;
        std::uint64_t db_rev = 0;
        std::uint64_t prefab_rev = 0;
        std::uint64_t doc_rev = 0;
        bool known = false, wanted = false, working = false;
    };
    struct Done;
    struct Mailbox;
    std::shared_ptr<const ThumbDbSnapshot> ensure_snapshot();
    void start(const std::string& name);
    bool take(Done done);
    void trim();
    Session& session_;
    bool wait_;
    std::unordered_map<std::string, Entry> entries_;  // "<size>:<path>" or "<size>:prefab:<path>"
    std::vector<std::string> wishes_;                 // the newest last
    std::vector<Picture> pictures_;
    std::vector<std::uint64_t> dropped_;
    std::shared_ptr<Mailbox> mailbox_;
    std::shared_ptr<const ThumbDbSnapshot> snapshot_;
    std::uint64_t snapshot_project_ = 0;
    std::uint64_t snapshot_db_rev_ = 0;
    std::size_t running_ = 0;
    std::uint64_t frame_ = 1, held_ = 0, next_key_ = 0;
    std::uint64_t project_ = 0;
};

}  // namespace jage::editor
