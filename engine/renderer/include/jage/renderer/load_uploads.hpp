#pragma once
// The loaders' way onto the device (manual 15, "Loader uploads"): staging of their own, copies in batches, one ticket a batch. Any thread.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/renderer/load_room.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/staging_pages.hpp"

namespace jage::renderer {

// Open: its batch is not submitted. Failed: refused, ended in error on the GPU or the device was lost; what the batch was to fill is undefined.
enum class UploadState : std::uint8_t { Open, Copying, Done, Failed };

class LoadUploads {
    struct Shared {
        rhi::Device* device = nullptr;
        rhi::QueueType queue = rhi::QueueType::Copy;
        std::atomic<UploadState> state{UploadState::Open};
        std::atomic<std::uint64_t> value{0};
        UploadState ask() noexcept;  // Copying: what the device says of the value; Done and Failed stay
    };

public:
    // `room`: what bounds the bytes reserved and on their way, shared with everything else that loads.
    explicit LoadUploads(rhi::Device& device) : LoadUploads(device, std::make_shared<LoadRoom>(free_beside(device))) {}
    LoadUploads(rhi::Device& device, std::shared_ptr<LoadRoom> room, rhi::QueueType queue = rhi::QueueType::Copy);
    ~LoadUploads();  // every Batch is gone before; waits for the copies on their way
    LoadUploads(const LoadUploads&) = delete;
    LoadUploads& operator=(const LoadUploads&) = delete;

    // The copies a part went with. A default one names no copy and is Done: bytes written where the GPU reads them.
    class Ticket {
    public:
        Ticket() = default;
        [[nodiscard]] UploadState state() const noexcept { return shared_ != nullptr ? shared_->ask() : UploadState::Done; }
        [[nodiscard]] bool ended() const noexcept { const UploadState s = state(); return s == UploadState::Done || s == UploadState::Failed; }
        [[nodiscard]] std::uint64_t value() const noexcept { return shared_ != nullptr ? shared_->value.load(std::memory_order_acquire) : 0; }  // on queue(); 0 while Open and for no copy
        friend bool operator==(const Ticket&, const Ticket&) = default;

    private:
        friend class LoadUploads;
        explicit Ticket(std::shared_ptr<Shared> s) : shared_(std::move(s)) {}
        std::shared_ptr<Shared> shared_;
    };

    struct Room {
        std::uint8_t* to = nullptr;  // write only
        rhi::BufferHandle buffer;    // the copies' source, at
        std::uint64_t offset = 0, size = 0;
        [[nodiscard]] bool valid() const noexcept { return to != nullptr; }
        [[nodiscard]] Room part(std::uint64_t at, std::uint64_t bytes) const noexcept { return Room{to + at, buffer, offset + at, bytes}; }
    };
    static constexpr std::uint64_t kAlign = rhi::StagingPages::kPageAlign;  // of a room's start
    enum class Wait : std::uint8_t { No, Yes, First };  // First: ahead of every other that waits (a part the frame's thread asked for)

    // One thread's open batch. It submits itself once the copies it sent before have ended, before it waits for room and when it goes; its thread submits it before other work, a decode above all.
    class Batch {
    public:
        explicit Batch(LoadUploads& uploads);
        ~Batch();
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;
        // Staging for `bytes`; a part takes all it needs in one call. Without room for it, it waits until nothing else is on its way and goes alone.
        // Invalid: no room now (Wait::No), or the device is lost or gives no memory.
        [[nodiscard]] Room reserve(std::uint64_t bytes, Wait wait = Wait::Yes);
        // The list the copies go into, on queue(), begun; null when the device gives none. Valid until the next reserve or submit.
        [[nodiscard]] rhi::CommandList* list() JAGE_LIFETIMEBOUND;
        void copy(const Room& from, rhi::BufferHandle to, std::uint64_t offset);  // all of `from`, a multiple of four bytes
        [[nodiscard]] Ticket ticket();  // of what was reserved and recorded since the last submit; keep it with the part
        Ticket submit();                // what is open, at once; Failed when the submit was refused

    private:
        std::shared_ptr<Shared>& open();
        LoadUploads& uploads_;
        std::shared_ptr<Shared> open_;
        Ticket sent_;                   // the last one it submitted
        rhi::CommandList* list_ = nullptr;
        std::vector<std::shared_ptr<void>> leases_;
        std::uint64_t bytes_ = 0;
        bool failed_ = false;
    };

    [[nodiscard]] rhi::QueueType queue() const noexcept { return queue_; }
    [[nodiscard]] bool wait(const Ticket& t);  // until it is Done (true) or Failed, also past a wait the device gives up; false at once for an Open one
    // At the hand-over, on the thread that submits the frame: its next graphics submit names the value as a wait, for the order of the memory.
    void order_frame(const Ticket& t);
    struct Stats { std::uint64_t in_flight = 0, peak = 0, staging = 0, completed_bytes = 0, completed_batches = 0, failed_batches = 0, waits = 0; };
    [[nodiscard]] Stats stats();  // asks the device
    void trim();                  // staging nobody used for a while goes; once a frame or between loads

private:
    struct Sent { std::shared_ptr<Shared> shared; rhi::CommandList* list = nullptr; std::vector<std::shared_ptr<void>> leases; std::uint64_t bytes = 0; };
    void reclaim();                                                                  // under mutex_: ended batches give their staging and list back
    [[nodiscard]] bool admit(std::uint64_t bytes, std::uint64_t& turn, Wait wait, bool& ask);  // takes the bytes, or a place in the line; `ask`: nobody knows whether they fit
    void wait_for_room();
    void wait_for_device();  // past a pause after a hang, or to the device's loss
    void leave(std::uint64_t turn);
    rhi::Device& device_;
    const std::shared_ptr<LoadRoom> space_;
    const rhi::QueueType queue_;
    rhi::StagingPages pages_;
    std::mutex mutex_;
    std::condition_variable room_;
    std::vector<Sent> sent_;
    std::vector<rhi::CommandList*> spare_lists_;
    std::uint64_t reserved_ = 0;         // open and on their way
    std::uint64_t next_turn_ = 0;
    std::vector<std::uint64_t> turns_;   // who waits, the next one first
    Stats stats_;
};

}  // namespace jage::renderer
