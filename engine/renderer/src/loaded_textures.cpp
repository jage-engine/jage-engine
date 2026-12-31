// source: own, manual 15 "Loaded textures"
// Textures the loaders make beside the frame and the step that hands them over (manual 15, "Loaded textures").
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "jage/core/profiler.hpp"
#include "loader_threads.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/gpu.hpp"
#include "shared_content.hpp"

namespace jage::renderer {

TextureStore::LoadedTexture TextureStore::load(LoadUploads::Batch& batch, const TextureLevels& from, LoadUploads::Wait wait, bool own) const {
    JAGE_PROFILE_ZONE("texture.load", "renderer");
    if (from.full.mips == 0 || from.skip >= from.full.mips || from.levels.empty() || from.levels.size() % from.full.mips != 0) return {};
    const std::vector<Bytes> kept = kept_of(from);
    const rhi::TextureDesc desc = kept_levels(from.full, from.skip);
    std::vector<Sub> subs;
    const std::uint64_t total = staging_layout(desc, kept.size(), subs);
    if (!levels_whole(desc, kept, subs)) return {};
    LoadedTexture t;
    std::uint64_t bytes = 0;
    for (const Bytes& level : kept) bytes += level.size();
    if (!own && shared_ != nullptr && bytes >= kSharedFrom) for (const Bytes& level : kept) t.content = SharedContent::content_of(t.content, level);
    if (t.content == 0 || !shared_->holds(t.content, this)) {
        const LoadUploads::Room room = batch.reserve(total, wait);
        if (!room.valid()) return {};
        write_levels(room.to, desc, kept, subs);
        const rhi::TextureHandle made = device_.create_texture(desc);
        rhi::CommandList* list = made.valid() ? batch.list() : nullptr;
        if (list == nullptr) {
            if (made.valid()) device_.destroy(made);
            return {};
        }
        record_copies(*list, made, room.buffer, subs, rhi::ResourceState::Common, rhi::ResourceState::Common, room.offset);
        t.texture = made;
        t.ticket = batch.ticket();
    }
    t.full = from.full;
    t.skip = from.skip;
    t.spilled_as = from.spilled_as;
    t.kept_bytes = bytes;
    split_chain(from.full, from.levels, from.skip, from.spilled_as, t.level_bytes, t.left_out);
    t.means = from.means;
    t.origin = from.origin;
    return t;
}

bool TextureStore::takes(const LoadedTexture& t) const {
    return t.valid() && t.skip == mip_skip(t.full.width, t.full.height, t.full.mips) && (t.texture.valid() || (shared_ != nullptr && shared_->holds(t.content, this)));
}

std::uint32_t TextureStore::hand_over(std::string_view key, LoadedTexture&& t) {
    if (const std::uint32_t existing = find(key)) { give_up(std::move(t)); return existing; }
    if (!takes(t)) return 0;
    if (t.origin.unfiltered != rhi::Format::Unknown) (void)resolve_unorm16_format(t.origin.unfiltered);  // says it once a format
    const rhi::TextureDesc desc = kept_levels(t.full, t.skip);
    const bool share = shared_ != nullptr && t.content != 0;
    rhi::TextureHandle texture;
    std::uint32_t index = share ? shared_->take(t.content, desc, this, texture) : rhi::kInvalidBindless;
    if (index == rhi::kInvalidBindless) {
        if (!t.texture.valid()) return 0;
        texture = std::exchange(t.texture, {});
        handed_over_.push_back(texture);
        if (share) index = shared_->keep(t.content, desc, this, texture, 0);
    }
    index = bind_upload(key, texture, desc, t.kept_bytes, index, false);
    if (index != 0 && t.origin.packed) by_key_.set(key, index, 4);
    if (t.full.type != rhi::TextureType::TextureCube) (void)keep_chain(key, t.full, desc, t.skip, index, t.spilled_as, std::move(t.level_bytes), std::move(t.left_out), std::move(t.source));
    keep_means(index, std::move(t.means));
    note_origin(index, t.origin);
    if (index != 0 && t.origin.decoded_from != rhi::Format::Unknown) {
        decoded_held_bytes_ += t.kept_bytes;
        note_decoded(key, t.origin.decoded_from, t.origin.all_bytes);
    }
    give_up(std::move(t));
    return index;
}

std::uint32_t TextureStore::find_offered(std::string_view key) {
    if (const std::uint32_t existing = find(key)) return existing;
    const auto it = std::ranges::find(offered_, key, &std::pair<std::string, LoadedTexture>::first);
    return it == offered_.end() ? 0 : hand_over(key, std::move(it->second));
}

void TextureStore::withdraw_offers() {
    for (auto& [key, t] : offered_) give_up(std::move(t));
    offered_.clear();
}

void TextureStore::end_hand_over() {
    if (handed_over_.empty()) return;
    std::vector<rhi::TextureBarrier> to_read;
    to_read.reserve(handed_over_.size());
    for (const rhi::TextureHandle t : handed_over_) to_read.push_back({t, rhi::ResourceState::Common, rhi::ResourceState::ShaderRead});
    rhi::CommandList* list = begin_upload_list("texture-hand-over");
    list->barrier(to_read, {});
    const std::uint64_t submit = submit_upload_list(list);
    if (shared_ != nullptr) for (const rhi::TextureHandle t : handed_over_) shared_->submitted(t, submit);
    handed_over_.clear();
}

void TextureStore::give_up(LoadedTexture&& t) const {
    const LoadedTexture gone = std::exchange(t, {});
    if (!gone.texture.valid()) return;
    if (gone.ticket.ended()) { device_.destroy(gone.texture); return; }
    const std::lock_guard lock(given_up_mutex_);
    given_up_.push_back({gone.ticket, gone.texture});
}

struct TextureStore::FineTexture {
    explicit FineTexture(TextureStore& owner, std::string name) : store(owner), key(std::move(name)) {}
    ~FineTexture() { store.give_up(std::move(made)); }
    TextureStore& store;
    std::string key, error;
    double height = 0;
    bool near_view = false, queued = false, seen = false;
    std::vector<std::string> mates;
    LoaderThreads::Detail rank{};
    [[nodiscard]] LoaderThreads::Detail demand() const { return {static_cast<std::uint8_t>(near_view ? 255 : 0), height}; }
    std::atomic<bool> ended{false}, wanted{true};
    bool missing = false;
    LoadedTexture made;
    struct Prepared { assets::TextureBlob image; TextureLevels levels; };
    std::unique_ptr<Prepared> cpu;

    void prepare(const assets::TextureHead& source, LoadUploads::Batch* batch, LoadUploads::Wait wait) {
        if (!wanted.load(std::memory_order_acquire)) return;
        missing = true;
        assets::TextureBlob blob;
        if (source.read) {
            const auto size = source.offset(source.sizes.size());
            std::vector<std::uint8_t> bytes;
            if (size > SIZE_MAX || !source.read(0, static_cast<std::size_t>(size), bytes, error) ||
                !assets::deserialize_texture(bytes, blob) || blob.width != source.width || blob.height != source.height ||
                blob.format != source.format || blob.srgb != source.srgb || blob.header_bytes != source.header_bytes || blob.mips.size() != source.sizes.size()) return;
            for (std::size_t i = 0; i < blob.mips.size(); ++i) if (blob.mips[i].bytes.size() != source.sizes[i]) return;
        } else {
            blob.width = source.width;
            blob.height = source.height;
            blob.format = source.format;
            blob.srgb = source.srgb;
            blob.mips = source.local;
        }
        TextureLevels levels;
        if (!store.levels_of(blob, levels)) return;
        missing = false;
        if (!wanted.load(std::memory_order_acquire)) return;
        if (batch) made = store.load(*batch, levels, wait, true);
        else {
            cpu = std::make_unique<Prepared>();
            cpu->image = std::move(blob);
            cpu->levels = std::move(levels);
        }
    }
};

void TextureStore::cancel_fine(const std::string* key) {
    if (key) {
        if (auto node = fine_.extract(*key); !node.empty()) node.mapped()->wanted.store(false, std::memory_order_release);
        return;
    }
    for (auto& pair : fine_) pair.second->wanted.store(false, std::memory_order_release);
    fine_.clear();
}

void TextureStore::want_head_detail(std::span<const std::pair<std::string, std::string>> uses, double height, bool near_view, bool together) {
    FineTexture* first = nullptr;
    for (const auto& use : uses) {
        const auto& key = use.first;
        const auto it = chains_.find(key);
        if (it == chains_.end() || head_whole(key)) continue;
        Chain& c = it->second;
        c.first_view |= near_view;
        c.managed = restoring_ = true;
        if (!c.source || streaming_ || tier_pending_ || c.next.valid() || c.reading) continue;
        auto& pending = fine_[key];
        if (!pending) pending = std::make_shared<FineTexture>(*this, key);
        pending->height = std::max(pending->height, height);
        pending->near_view |= near_view;
        if (!together) continue;
        if (!first) first = pending.get();
        else if (pending.get() != first && std::ranges::find(first->mates, key) == first->mates.end()) {
            first->mates.push_back(key);
            pending->mates.push_back(first->key);
        }
    }
}

std::size_t TextureStore::loading_details() const {
    std::size_t count = 0;
    for (const auto& pair : fine_) {
        const auto& item = *pair.second;
        if (!item.ended.load(std::memory_order_acquire) || !item.made.ticket.ended()) ++count;
    }
    return count;
}

bool TextureStore::make_detail(const TextureLevels& from, LoadedTexture& made) {
    const auto kept = kept_of(from);
    const auto desc = kept_levels(from.full, from.skip);
    std::vector<Sub> subs;
    const auto total = staging_layout(desc, kept.size(), subs);
    if (!levels_whole(desc, kept, subs)) return false;
    std::uint64_t submit = 0;
    made.texture = copy_texture(desc, kept, subs, total, true, submit);
    if (!made.texture.valid()) return false;
    made.full = from.full;
    made.skip = from.skip;
    for (const Bytes& level : kept) made.kept_bytes += level.size();
    return true;
}

std::uint64_t TextureStore::load_details(LoaderThreads& loaders, std::int64_t until) {
    if (fine_.empty()) return 0;
    if (streaming_ || tier_pending_) { cancel_fine(); return 0; }
    JAGE_PROFILE_ZONE("texture.load_details", "renderer");
    const bool owner = !loaders.uploads();
    const bool background = loaders.queue_width() != 0;
    std::vector<FineTexture*> order;
    std::uint64_t holding = 0;
    for (auto& [key, request] : fine_) {
        request->seen = false;
        if (auto& retry = chains_.at(key).retry; retry) --retry;
        if (!request->queued || request->rank.moved(request->demand())) {
            request->rank = request->demand();
            if (request->queued && !request->ended.load(std::memory_order_acquire)) loaders.rank(request.get(), request->rank);
        }
        order.push_back(request.get());
        if (owner && request->queued) holding += chains_.at(key).total_bytes;
    }
    std::stable_sort(order.begin(), order.end(), [](const auto* a, const auto* b) {
        if (a->near_view != b->near_view) return a->near_view;
        return a->height > b->height;
    });
    std::uint64_t bytes = 0;
    std::vector<std::string> finished;
    std::vector<FineTexture*> group;
    for (auto* request : order) {
        if (request->seen) continue;
        group.assign(1, request);
        request->seen = true;
        bool started = false;
        std::uint64_t need = 0;
        for (std::size_t i = 0; i < group.size(); ++i) {
            const auto* item = group[i];
            started |= item->queued;
            if (!item->queued) need += chains_.at(item->key).total_bytes;
            for (const auto& mate : item->mates) {
                const auto it = fine_.find(mate);
                if (it == fine_.end() || it->second->seen) continue;
                it->second->seen = true;
                group.push_back(it->second.get());
            }
        }
        if (std::ranges::any_of(group, [&](const auto* item) { return chains_.at(item->key).retry != 0; })) continue;
        if (owner && !started && holding && !loaders.room()->fits(holding + need)) continue;
        holding += need;
        bool ready = true;
        for (auto* item : group) {
            if (!item->queued) {
                item->queued = true;
                ready = false;
                auto source = chains_.at(item->key).source;
                std::vector<std::string> files;
                if (!source->file.empty()) files.push_back(source->file);
                if (background) {
                    loaders.run(item, [task = fine_.at(item->key), source](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
                        task->prepare(*source, batch, wait);
                        task->ended.store(true, std::memory_order_release);
                    }, std::move(files), item->rank, &item->wanted);
                } else {
                    item->error = "no loader thread available";
                    item->ended.store(true, std::memory_order_release);
                }
            }
            if (!item->ended.load(std::memory_order_acquire) || !item->made.ticket.ended()) ready = false;
        }
        if (!ready || (owner && bytes && platform::monotonic_ns() >= until)) continue;
        std::size_t bound = 0;
        for (auto* item : group) {
            const auto& c = chains_.at(item->key);
            auto& t = item->made;
            if (owner && (!item->cpu || !make_detail(item->cpu->levels, t))) break;
            if (!t.texture.valid() || t.ticket.state() != UploadState::Done || !takes(t) || t.full.mips != c.full.mips ||
                t.full.format != c.full.format || !descs_.contains(item->key)) break;
            if (!owner) loaders.uploads()->order_frame(t.ticket);
            if (!device_.rebind_bindless(c.index, t.texture)) break;
            ++bound;
        }
        for (std::size_t i = 0; i < group.size(); ++i) {
            auto& item = *group[i];
            auto& c = chains_.at(item.key);
            if (bound != group.size()) {
                if (i < bound) (void)device_.rebind_bindless(c.index, descs_.at(item.key).first);
                if (item.missing) {
                    source_failed(item.key, c, item.error.empty() ? "could not read fine texture levels" : item.error);
                    finished.push_back(item.key);
                    continue;
                }
                if (!group[bound]->missing) {
                    if (i == bound) retry_texture(item.key, c);
                    else c.retry = 60;
                }
                give_up(std::move(item.made));
                item.made = {};
                item.cpu.reset();
                item.queued = false;
                item.ended.store(false, std::memory_order_relaxed);
                continue;
            }
            finished.push_back(item.key);
            auto& t = item.made;
            c.next = std::exchange(t.texture, {});
            c.next_skip = t.skip;
            if (!owner) handed_over_.push_back(c.next);
            finish_rebind(item.key, c);
            if (!c.source->read) c.source.reset();
            c.first_view = false;
            bytes += t.kept_bytes;
            ++mip_stats_.rebound;
        }
    }
    for (const auto& key : finished) cancel_fine(&key);
    return bytes;
}

void TextureStore::free_given_up() {
    const std::lock_guard lock(given_up_mutex_);
    std::erase_if(given_up_, [this](const GivenUp& g) {
        if (!g.ticket.ended()) return false;
        device_.destroy(g.texture);
        return true;
    });
}

}  // namespace jage::renderer
