#pragma once
// The texture reads of a renderer's streamed assets, one for each content, whichever material or loader asks. source: own, manual 15 "Texture reads"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/memory.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/load_room.hpp"

namespace jage::renderer {

class TextureReads;

// What a loader has read or decoded and no store took yet. A texture's share leaves with its texels, whichever loader binds it.
class PreparedBytes {
public:
    // `space`: counted there too.
    explicit PreparedBytes(std::atomic<std::uint64_t>& pool, std::shared_ptr<LoadRoom> space = nullptr) noexcept : space_(std::move(space)), held_(pool) {}
    void add(std::uint64_t bytes) {
        if (space_ != nullptr) space_->add(bytes);
        const std::lock_guard lock(mutex_);
        now_ += bytes;
        peak_ = std::max(peak_, now_);
        held_.set(now_);
    }
    void sub(std::uint64_t bytes) {
        const std::lock_guard lock(mutex_);
        const std::uint64_t left = std::min(now_, bytes);
        if (space_ != nullptr) space_->sub(left);
        now_ -= left;
        held_.set(now_);
    }
    [[nodiscard]] std::uint64_t now() const { const std::lock_guard lock(mutex_); return now_; }
    [[nodiscard]] std::uint64_t peak() const { const std::lock_guard lock(mutex_); return peak_; }

private:
    const std::shared_ptr<LoadRoom> space_;
    mutable std::mutex mutex_;
    std::uint64_t now_ = 0, peak_ = 0;
    core::MemoryShare held_;
};

// What a loader thread does once for everyone who waits for it.
class OneLoad {
public:
    [[nodiscard]] bool ended() const noexcept { return ended_.load(std::memory_order_acquire); }
    // Runs `then` once it has ended: at once, or on the loader's thread.
    void when_ended(std::function<void()> then) {
        {
            const std::lock_guard lock(mutex_);
            if (!ended()) { waiting_.push_back(std::move(then)); return; }
        }
        then();
    }
    // The loader's: whoever waits for it goes on.
    void end() {
        std::vector<std::function<void()>> waiting;
        {
            const std::lock_guard lock(mutex_);
            ended_.store(true, std::memory_order_release);
            waiting.swap(waiting_);
        }
        for (const std::function<void()>& then : waiting) then();
    }
    std::once_flag once;

private:
    std::mutex mutex_;
    std::atomic<bool> ended_{false};
    std::vector<std::function<void()>> waiting_;
};

// One texture on its way into the store. `read_once` writes it, then the loader thread `load` gives it to, then the store's owner thread.
struct TextureRead {
    TextureRead(const TextureStore& into, std::shared_ptr<PreparedBytes> counted_by, std::string reference, std::string slot, const MaterialTextureSpec& as, const MaterialTextureImport& with)
        : store(into), prepared(std::move(counted_by)), key(std::move(reference)), property(std::move(slot)), spec(as), import(with) {}
    ~TextureRead();
    TextureRead(const TextureRead&) = delete;
    TextureRead& operator=(const TextureRead&) = delete;

    // The read's or the loader's: what it holds on the CPU from now on.
    void count(std::uint64_t held) { if (bytes != 0) prepared->sub(bytes); bytes = held; if (held != 0) prepared->add(held); }
    // The owner's thread: the store has them under `stored_as`, or needs none; who asks from now on finds the store.
    void take(const std::string& stored_as);

    // Whether nothing is left to load of it: read here, or its loader is through (its copies may still be on their way).
    [[nodiscard]] bool loaded() const noexcept { return !to_load || load.ended(); }

    const TextureStore& store;
    std::once_flag read_once;
    OneLoad load;
    std::shared_ptr<PreparedBytes> prepared;
    std::string key, property;         // the reference, and the slot and the settings of the material that asked first
    MaterialTextureSpec spec;
    MaterialTextureImport import;
    // the read's, the same for every material after it
    bool missing = false;              // no file, or none that reads
    bool to_load = false;              // a loader thread does the rest
    std::uint64_t reserve = 0;         // what decoding it holds at most
    bool cached = false;               // under `cache_key` in the derivation cache or the pack
    core::Sha256 cache_key;
    std::string unread;                // what a build's entry that does not read says; empty: the material reads it again for itself
    bool own = false;                  // never another renderer's texture
    std::string pack_error;
    // the read's, then the loader's
    std::vector<std::uint8_t> file;
    assets::Image image;
    bool decoded = false;              // `image` holds a map the read decoded (a built-in or alpha-rewritten)
    std::string model_path, model_image, model_file, assets_dir;
    assets::ModelTextureRole model_role = assets::ModelTextureRole::Color;
    std::shared_ptr<const assets::Model> model;
    DerivedTexturePlan plan;
    bool has_plan = false;
    assets::TextureHead head;
    std::shared_ptr<const assets::TextureHead> level_source;
    assets::TextureBlob blob;
    bool has_blob = false, from_cache = false, was_derived = false;
    std::vector<assets::Image> mips;
    assets::TextureFile texture_file;
    bool is_texture_file = false;
    TextureStore::LoadedTexture made;  // the store takes it at the next hand-over
    bool skipped = false;              // the loader that was to load it ended
    std::uint64_t bytes = 0;
    // the owner's thread
    bool taken = false;
    std::string store_key;

private:
    friend class TextureReads;
    TextureReads* reads_ = nullptr;    // none for a read nobody else may join
    std::string content_;
};

class TextureReads {
public:
    // The read of `content` that a material waits for, else a new one `make` gives (`fresh`).
    template <class Make> [[nodiscard]] std::shared_ptr<TextureRead> ask(const std::string& content, bool& fresh, const Make& make) {
        const std::lock_guard lock(mutex_);
        Open& open = open_[content];
        std::shared_ptr<TextureRead> read = open.held.lock();
        fresh = read == nullptr;
        if (fresh) {
            read = make();
            read->reads_ = this;
            read->content_ = content;
            open = {read, read.get()};
        }
        return read;
    }
    [[nodiscard]] std::size_t open() const { const std::lock_guard lock(mutex_); return open_.size(); }

private:
    friend struct TextureRead;
    // Nobody joins `read` any more.
    void close(const TextureRead& read) {
        const std::lock_guard lock(mutex_);
        if (const auto it = open_.find(read.content_); it != open_.end() && it->second.read == &read) open_.erase(it);
    }
    struct Open { std::weak_ptr<TextureRead> held; const TextureRead* read = nullptr; };
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Open> open_;
};

inline TextureRead::~TextureRead() {
    if (reads_ != nullptr) reads_->close(*this);
    store.give_up(std::move(made));
    if (bytes != 0) prepared->sub(bytes);
}

inline void TextureRead::take(const std::string& stored_as) {
    if (!std::exchange(taken, true)) {
        blob = {};
        mips = {};
        texture_file = {};
        store.give_up(std::move(made));
        if (bytes != 0) prepared->sub(std::exchange(bytes, 0));
    }
    store_key = stored_as;
    if (reads_ != nullptr) reads_->close(*this);
}

}  // namespace jage::renderer
