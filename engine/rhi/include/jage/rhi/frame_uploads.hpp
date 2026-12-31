#pragma once
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

// The frame's upload path under one bound, copies asked first ahead (manual 08, "Frame uploads"); one thread.
class FrameUploads {
public:
    using Ticket = std::uint64_t;
    enum class Mode : std::uint8_t { Bounded, Unbounded };  // Unbounded: hidden, held and loading frames, and a settle

    FrameUploads(Device& device, std::uint64_t bound) noexcept : device_(device), bound_(bound), ring_bound_(bound) {}
    ~FrameUploads();
    FrameUploads(const FrameUploads&) = delete;
    FrameUploads& operator=(const FrameUploads&) = delete;

    // A 2D texture made in its first band's frame (no handle to unwritten memory); every band leaves it in ShaderRead. `desc.mips` levels:
    // `pixels` holds them one after the other, each tightly packed; the texture is ready once every level is recorded.
    [[nodiscard]] Ticket texture(const TextureDesc& desc, std::vector<std::uint8_t> pixels);
    // Rows of `region` copied in bands from `before` to `after`; `first`: ahead of every request without it.
    [[nodiscard]] Ticket copy(TextureHandle texture, const TextureRegion& region, std::vector<std::uint8_t> rows, ResourceState before, ResourceState after, bool first = false);
    // Its last band was recorded: a list submitted after the one `record` was given reads it.
    [[nodiscard]] bool ready(Ticket t) const noexcept;
    // The texture of a ready texture request, handed over once; invalid before.
    [[nodiscard]] TextureHandle take(Ticket t);
    // The request is no longer wanted: dropped, a texture it already made destroyed.
    void cancel(Ticket t);
    [[nodiscard]] std::size_t pending() const noexcept { return queue_.size(); }
    [[nodiscard]] std::uint64_t pending_bytes() const noexcept;
    // Records bands at the head of `list` (outside a pass), submitted before the next record; the bytes recorded.
    std::uint64_t record(CommandList& list, Mode mode);
    [[nodiscard]] std::uint64_t bound() const noexcept { return bound_; }
    void set_bound(std::uint64_t bound) noexcept { bound_ = bound; }

private:
    struct Request {
        Ticket ticket = 0;
        bool make = false;           // a texture request: made at its first band
        bool first = false;          // recorded ahead of the requests without it
        TextureDesc desc;            // a texture request's; copy: the target's, for its format
        std::string name;            // what desc.name views
        TextureHandle texture;
        TextureRegion region;        // the rectangle; a texture request: its whole mip 0
        std::vector<std::uint8_t> bytes;
        ResourceState before = ResourceState::Undefined, after = ResourceState::ShaderRead;
        std::uint32_t done_rows = 0;  // rows (block rows) of `level` recorded
        std::uint32_t rows = 0, row_bytes = 0;  // level 0's
        std::uint32_t levels = 1, level = 0;    // a texture request's mips and the one being recorded
        std::size_t level_offset = 0;           // where `level` starts in `bytes`
    };
    struct Level { TextureRegion region; std::uint32_t rows = 0, row_bytes = 0; };
    [[nodiscard]] static Level level_of(const Request& rq, std::uint32_t level) noexcept;
    [[nodiscard]] static bool finished(const Request& rq) noexcept;
    Device& device_;
    std::uint64_t bound_ = 0;
    std::uint64_t ring_bound_ = 0;                    // the bound it was made with: the ring's slots are sized by it
    Ticket next_ = 1;
    std::deque<Request> queue_;
    std::unordered_map<Ticket, TextureHandle> made_;  // ready texture requests not taken yet
    BufferHandle staging_;                            // the last record's buffer of its own, alive until its list was submitted

    // Bounded records use a ring of frames_in_flight + 1 Upload buffers, one per device frame, reused once that frame completed;
    // a band the slot cannot hold waits for the next frame; an Unbounded record, or a frame's first band too large alone, takes a buffer of its own.
    struct Slot { BufferHandle buffer; std::uint64_t size = 0, frame = ~std::uint64_t{0}, used = 0; };
    std::vector<Slot> ring_;
    [[nodiscard]] Slot* frame_slot();
public:
    [[nodiscard]] std::uint64_t ring_bytes() const noexcept;     // the ring's buffers
    // One slot: four times the bound plus the bands' alignment, so rows padded to the copy pitch up to four times their bytes fit a frame.
    [[nodiscard]] std::uint64_t slot_bytes() const noexcept { return ring_bound_ * kRingSlotBounds + 4096; }
    static constexpr std::uint64_t kRingSlotBounds = 4;
    [[nodiscard]] std::uint64_t own_buffers() const noexcept { return own_buffers_; }  // records that took a buffer of their own
private:
    std::uint64_t own_buffers_ = 0;
};

}  // namespace jage::rhi
