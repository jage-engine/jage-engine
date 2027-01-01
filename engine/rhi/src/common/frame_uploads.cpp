#include "jage/rhi/frame_uploads.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace jage::rhi {

namespace {
// Rows of a copy: texel rows, or block rows of a compressed format, and the bytes of one tightly packed.
void copy_rows(Format format, std::uint32_t width, std::uint32_t height, std::uint32_t& rows, std::uint32_t& row_bytes) noexcept {
    const std::uint32_t bw = format_block_width(format), bh = format_block_height(format);
    rows = (height + bh - 1) / bh;
    row_bytes = (width + bw - 1) / bw * format_bytes_per_block(format);
}
}  // namespace

FrameUploads::~FrameUploads() {
    if (staging_.valid()) device_.destroy(staging_);
    for (const Slot& s : ring_) if (s.buffer.valid()) device_.destroy(s.buffer);
    for (const Request& rq : queue_) if (rq.make && rq.texture.valid()) device_.destroy(rq.texture);
    for (const auto& [ticket, texture] : made_) if (texture.valid()) device_.destroy(texture);
}

FrameUploads::Level FrameUploads::level_of(const Request& rq, std::uint32_t level) noexcept {
    if (level == 0) return Level{rq.region, rq.rows, rq.row_bytes};
    Level l;
    const std::uint32_t w = std::max(1u, rq.desc.width >> level), h = std::max(1u, rq.desc.height >> level);
    l.region = TextureRegion{level, 0, 0, 0, 0, w, h, 1};
    copy_rows(rq.desc.format, w, h, l.rows, l.row_bytes);
    return l;
}

bool FrameUploads::finished(const Request& rq) noexcept { return rq.level + 1 >= rq.levels && rq.done_rows == level_of(rq, rq.level).rows; }

FrameUploads::Ticket FrameUploads::texture(const TextureDesc& desc, std::vector<std::uint8_t> pixels) {
    Request rq;
    rq.make = true;
    rq.desc = desc;
    rq.desc.type = TextureType::Texture2D;
    std::uint32_t full = 1;
    for (std::uint32_t e = std::max(desc.width, desc.height); e > 1; e >>= 1) ++full;
    rq.levels = std::clamp(desc.mips, 1u, full);
    rq.desc.mips = rq.levels;
    rq.desc.layers = rq.desc.depth = rq.desc.samples = 1;
    rq.desc.usage |= TextureUsage::CopyDest;
    rq.name = std::string(desc.name);
    rq.desc.name = {};
    rq.region = TextureRegion{0, 0, 0, 0, 0, desc.width, desc.height, 1};
    copy_rows(desc.format, desc.width, desc.height, rq.rows, rq.row_bytes);
    std::size_t bytes = 0;
    for (std::uint32_t l = 0; l < rq.levels; ++l) { const Level lv = level_of(rq, l); bytes += static_cast<std::size_t>(lv.rows) * lv.row_bytes; }
    if (desc.width == 0 || desc.height == 0 || pixels.size() < bytes) return 0;
    rq.bytes = std::move(pixels);
    rq.before = ResourceState::Common;
    rq.after = ResourceState::ShaderRead;
    rq.ticket = next_++;
    queue_.push_back(std::move(rq));
    return queue_.back().ticket;
}

FrameUploads::Ticket FrameUploads::copy(TextureHandle texture, const TextureRegion& region, std::vector<std::uint8_t> rows, ResourceState before, ResourceState after, bool first) {
    if (!device_.alive(texture)) return 0;
    Request rq;
    rq.desc = device_.texture_desc(texture);
    rq.desc.name = {};
    rq.texture = texture;
    rq.region = region;
    const std::uint32_t mw = std::max(1u, rq.desc.width >> region.mip), mh = std::max(1u, rq.desc.height >> region.mip);
    if (rq.region.width == 0) rq.region.width = mw - std::min(mw, region.x);
    if (rq.region.height == 0) rq.region.height = mh - std::min(mh, region.y);
    rq.region.depth = 1;
    if (rq.region.width == 0 || rq.region.height == 0 || region.x + rq.region.width > mw || region.y + rq.region.height > mh) return 0;
    copy_rows(rq.desc.format, rq.region.width, rq.region.height, rq.rows, rq.row_bytes);
    if (rows.size() < static_cast<std::size_t>(rq.rows) * rq.row_bytes) return 0;
    rq.bytes = std::move(rows);
    rq.before = before;
    rq.after = after;
    rq.first = first;
    rq.ticket = next_++;
    queue_.push_back(std::move(rq));
    return queue_.back().ticket;
}

bool FrameUploads::ready(Ticket t) const noexcept {
    if (t == 0 || t >= next_) return false;
    return std::none_of(queue_.begin(), queue_.end(), [t](const Request& rq) { return rq.ticket == t; });
}

TextureHandle FrameUploads::take(Ticket t) {
    const auto it = made_.find(t);
    if (it == made_.end()) return {};
    const TextureHandle h = it->second;
    made_.erase(it);
    return h;
}

void FrameUploads::cancel(Ticket t) {
    if (const TextureHandle h = take(t); h.valid()) device_.destroy(h);
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->ticket != t) continue;
        if (it->make && it->texture.valid()) device_.destroy(it->texture);
        queue_.erase(it);
        return;
    }
}

std::uint64_t FrameUploads::pending_bytes() const noexcept {
    std::uint64_t n = 0;
    for (const Request& rq : queue_)
        for (std::uint32_t l = rq.level; l < rq.levels; ++l) {
            const Level lv = level_of(rq, l);
            n += static_cast<std::uint64_t>(lv.rows - (l == rq.level ? rq.done_rows : 0u)) * lv.row_bytes;
        }
    return n;
}

std::uint64_t FrameUploads::ring_bytes() const noexcept {
    std::uint64_t n = 0;
    for (const Slot& s : ring_) n += s.size;
    return n;
}

// The frame's slot: the one a record of this frame took, else one whose frame completed (begin_frame waited for it); null when none is free.
FrameUploads::Slot* FrameUploads::frame_slot() {
    const std::uint64_t frame = device_.frame_index(), in_flight = device_.frames_in_flight();
    if (ring_.empty()) ring_.resize(static_cast<std::size_t>(in_flight) + 1);
    Slot* pick = nullptr;
    for (Slot& s : ring_) if (s.frame == frame) pick = &s;
    if (pick == nullptr)
        for (Slot& s : ring_)
            if (s.frame == ~std::uint64_t{0} || s.frame + in_flight <= frame) { pick = &s; pick->frame = frame; pick->used = 0; break; }
    if (pick == nullptr) return nullptr;
    if (!pick->buffer.valid()) {
        BufferDesc sd;
        sd.size = slot_bytes();
        sd.memory = MemoryKind::Upload;
        sd.usage = BufferUsage::CopySource;
        sd.name = "frame-uploads-ring";
        pick->buffer = device_.create_buffer(sd);
        if (!pick->buffer.valid()) return nullptr;
        pick->size = sd.size;
    }
    return pick;
}

std::uint64_t FrameUploads::record(CommandList& list, Mode mode) {
    if (!device_.takes_work()) return 0;  // the list will be refused: everything stays queued
    // the last record's staging: its list was submitted since, and the device defers the release past its frame
    if (staging_.valid()) device_.destroy(std::exchange(staging_, BufferHandle{}));
    struct Band { Request* rq; std::uint32_t level, first, rows, pitch; std::uint64_t offset; std::size_t source; };
    std::vector<Band> bands;
    // the bound counts the rows' bytes; a band whose padded rows the ring slot cannot hold waits a frame
    std::uint64_t spent = 0, laid = 0;
    Slot* slot = mode == Mode::Bounded ? frame_slot() : nullptr;
    const std::uint64_t base = slot != nullptr ? (slot->used + 511) & ~std::uint64_t{511} : 0;
    std::uint64_t room = slot != nullptr ? (slot->size > base ? slot->size - base : 0) : ~std::uint64_t{0};
    std::vector<Request*> order;
    order.reserve(queue_.size());
    for (Request& rq : queue_) if (rq.first) order.push_back(&rq);
    for (Request& rq : queue_) if (!rq.first) order.push_back(&rq);
    bool full = false;
    for (Request* const next : order) {
        Request& rq = *next;
        // one band per level: a texture's levels follow each other in the same record while the bound allows
        std::uint32_t level = rq.level, done = rq.done_rows;
        std::size_t source = rq.level_offset;
        for (;;) {
            const Level lv = level_of(rq, level);
            const std::uint32_t pitch = texture_copy_pitch(lv.row_bytes);
            const std::uint32_t left = lv.rows - done;
            std::uint32_t take = left;
            const std::uint64_t at = (laid + 511) & ~std::uint64_t{511};
            if (mode == Mode::Bounded) {
                const std::uint64_t fit = (bound_ > spent ? bound_ - spent : 0) / std::max<std::uint32_t>(lv.row_bytes, 1u);
                if (fit == 0 && !bands.empty()) { full = true; break; }
                take = static_cast<std::uint32_t>(std::min<std::uint64_t>(left, std::max<std::uint64_t>(fit, 1)));
                const std::uint64_t rows_room = room > at ? (room - at) / pitch : 0;
                if (rows_room == 0 && !bands.empty()) { full = true; break; }
                if (rows_room == 0) room = ~std::uint64_t{0};  // the frame's first band alone: a buffer of its own
                else take = static_cast<std::uint32_t>(std::min<std::uint64_t>(take, rows_room));
            }
            bands.push_back(Band{&rq, level, done, take, pitch, at, source});
            spent += static_cast<std::uint64_t>(take) * lv.row_bytes;
            laid = at + static_cast<std::uint64_t>(take) * pitch;
            if (take < left) { full = true; break; }
            if (level + 1 >= rq.levels) break;
            source += static_cast<std::size_t>(lv.rows) * lv.row_bytes;
            ++level;
            done = 0;
        }
        if (full) break;
    }
    if (bands.empty()) return 0;
    BufferHandle staging;
    if (slot != nullptr && room != ~std::uint64_t{0}) {
        staging = slot->buffer;
        slot->used = base + laid;
    } else {
        slot = nullptr;
        BufferDesc sd;
        sd.size = laid;
        sd.memory = MemoryKind::Upload;
        sd.usage = BufferUsage::CopySource;
        sd.name = "frame-uploads";
        staging = device_.create_buffer(sd);
        if (staging.valid()) ++own_buffers_;
    }
    auto* mapped = staging.valid() ? static_cast<std::uint8_t*>(device_.map(staging)) : nullptr;
    if (mapped == nullptr) {
        if (staging.valid() && slot == nullptr) device_.destroy(staging);
        return 0;
    }
    const std::uint64_t at_base = slot != nullptr ? base : 0;
    for (Band& b : bands) {
        b.offset += at_base;
        const std::uint32_t row_bytes = level_of(*b.rq, b.level).row_bytes;
        for (std::uint32_t r = 0; r < b.rows; ++r)
            std::memcpy(mapped + b.offset + static_cast<std::uint64_t>(r) * b.pitch, b.rq->bytes.data() + b.source + static_cast<std::size_t>(b.first + r) * row_bytes, row_bytes);
    }
    device_.unmap(staging);
    for (const Band& b : bands) {
        Request& rq = *b.rq;
        if (finished(rq)) continue;
        if (rq.make && !rq.texture.valid()) {
            rq.desc.name = rq.name;
            rq.texture = device_.create_texture(rq.desc);
            rq.desc.name = {};
        }
        if (!rq.texture.valid()) {
            rq.level = rq.levels - 1;  // a texture the device refused: ready, with no texture
            rq.done_rows = level_of(rq, rq.level).rows;
            continue;
        }
        const Level lv = level_of(rq, b.level);
        // every band moves its level into CopyDest and back, so a texture drawn between bands is in its read state in every frame
        const TextureRange range{lv.region.mip, 1, lv.region.layer, 1};
        if (const ResourceState from = b.first == 0 ? rq.before : rq.after; from != ResourceState::CopyDest) {
            const TextureBarrier to[] = {{rq.texture, from, ResourceState::CopyDest, range}};
            list.barrier(to, {});
        }
        const std::uint32_t block = format_block_height(rq.desc.format);
        TextureRegion region = lv.region;
        region.y = lv.region.y + b.first * block;
        region.height = std::min(b.rows * block, lv.region.height - b.first * block);
        list.copy_buffer_to_texture(staging, b.offset, b.pitch, rq.texture, region);
        rq.level = b.level;
        rq.level_offset = b.source;
        rq.done_rows = b.first + b.rows;
        if (rq.done_rows == lv.rows && rq.level + 1 < rq.levels) {
            rq.level_offset += static_cast<std::size_t>(lv.rows) * lv.row_bytes;
            ++rq.level;
            rq.done_rows = 0;
        }
        if (rq.after != ResourceState::CopyDest) {
            const TextureBarrier to[] = {{rq.texture, ResourceState::CopyDest, rq.after, range}};
            list.barrier(to, {});
        }
    }
    if (slot == nullptr) staging_ = staging;
    for (auto it = queue_.begin(); it != queue_.end();) {
        if (!finished(*it)) { ++it; continue; }
        if (it->make) made_[it->ticket] = it->texture;
        it = queue_.erase(it);
    }
    device_.count_ui_uploads(spent);
    return spent;
}

}  // namespace jage::rhi
