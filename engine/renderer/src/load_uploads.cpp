// source: own, manual 15 "Loader uploads"
#include "jage/renderer/load_uploads.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <thread>
#include <utility>

#include "jage/core/frame_thread.hpp"

namespace jage::renderer {
namespace {
constexpr std::uint64_t aligned(std::uint64_t bytes) noexcept { return (bytes + LoadUploads::kAlign - 1) & ~(LoadUploads::kAlign - 1); }
}  // namespace

UploadState LoadUploads::Shared::ask() noexcept {
    UploadState now = state.load(std::memory_order_acquire);
    if (now != UploadState::Copying) return now;
    const rhi::SubmitState said = device->submit_state(queue, value.load(std::memory_order_acquire));
    if (said == rhi::SubmitState::Pending) return now;
    const UploadState ended = said == rhi::SubmitState::Done ? UploadState::Done : UploadState::Failed;
    return state.compare_exchange_strong(now, ended, std::memory_order_acq_rel) ? ended : now;
}

LoadUploads::LoadUploads(rhi::Device& device, std::shared_ptr<LoadRoom> room, rhi::QueueType queue) : device_(device), space_(std::move(room)), queue_(queue) {}

LoadUploads::~LoadUploads() {
    for (const Sent& s : sent_) (void)wait(Ticket(s.shared));
    reclaim();
    for (rhi::CommandList* l : spare_lists_) device_.destroy_command_list(l);
    pages_.clear(device_);
}

void LoadUploads::reclaim() {
    const std::uint64_t before = reserved_;
    std::erase_if(sent_, [&](Sent& s) {
        const UploadState state = s.shared->ask();
        if (state == UploadState::Copying) return false;
        reserved_ -= s.bytes;
        space_->sub(s.bytes);
        ++(state == UploadState::Done ? stats_.completed_batches : stats_.failed_batches);
        if (state == UploadState::Done) stats_.completed_bytes += s.bytes;
        spare_lists_.push_back(s.list);
        return true;
    });
    if (reserved_ != before) room_.notify_all();
}

bool LoadUploads::admit(std::uint64_t bytes, std::uint64_t& turn, Wait wait, bool& ask) {
    const std::lock_guard lock(mutex_);
    reclaim();
    const LoadRoom::Answer room = reserved_ == 0 ? LoadRoom::Answer::Fits : space_->look(bytes);
    ask = room == LoadRoom::Answer::Ask;
    if (ask) return false;
    const bool mine = turns_.empty() || turns_.front() == turn || (turn == 0 && wait == Wait::First);
    if (mine && room == LoadRoom::Answer::Fits) {
        reserved_ += bytes;
        space_->add(bytes);
        stats_.peak = std::max(stats_.peak, reserved_);
        std::erase(turns_, turn);
        if (!turns_.empty()) room_.notify_all();
        turn = 0;
        return true;
    }
    if (turn == 0 && wait != Wait::No) {
        turn = ++next_turn_;
        turns_.insert(wait == Wait::First ? turns_.begin() : turns_.end(), turn);
        ++stats_.waits;
    }
    return false;
}

void LoadUploads::leave(std::uint64_t turn) {
    const std::lock_guard lock(mutex_);
    std::erase(turns_, turn);
    room_.notify_all();
}

void LoadUploads::wait_for_room() {
    std::shared_ptr<Shared> oldest;
    {
        std::unique_lock lock(mutex_);
        for (const Sent& s : sent_) if (oldest == nullptr || s.shared->value.load(std::memory_order_acquire) < oldest->value.load(std::memory_order_acquire)) oldest = s.shared;
        // what is reserved lies in other threads' open batches: they submit before they wait themselves
        if (oldest == nullptr) { room_.wait_for(lock, std::chrono::milliseconds(2)); return; }
    }
    (void)wait(Ticket(oldest));
    const std::lock_guard lock(mutex_);
    reclaim();
}

// A paused device refuses every list, and a part refused twice stays without its contents.
void LoadUploads::wait_for_device() {
    if (device_.takes_work()) return;
    const core::LoadWait here("the graphics card after a hang");
    while (!device_.takes_work() && device_.lost_reason().empty()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

bool LoadUploads::wait(const Ticket& t) {
    if (t.state() == UploadState::Copying) {
        const core::LoadWait here("the copies of a load");
        device_.wait(queue_, t.value());
        // a device gives a wait up after any failure before it; the copy still runs, so its staging and blocks stay taken
        while (t.state() == UploadState::Copying) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            device_.wait(queue_, t.value());
        }
    }
    return t.state() == UploadState::Done;
}

void LoadUploads::order_frame(const Ticket& t) {
    if (const std::uint64_t value = t.value(); value != 0) device_.queue_wait(rhi::QueueType::Graphics, queue_, value);
}

LoadUploads::Stats LoadUploads::stats() {
    const std::lock_guard lock(mutex_);
    reclaim();
    Stats s = stats_;
    s.in_flight = reserved_;
    s.staging = pages_.bytes();
    return s;
}

void LoadUploads::trim() {
    { const std::lock_guard lock(mutex_); reclaim(); }
    pages_.trim(device_);
}

LoadUploads::Batch::Batch(LoadUploads& uploads) : uploads_(uploads) {}

LoadUploads::Batch::~Batch() { (void)submit(); }

std::shared_ptr<LoadUploads::Shared>& LoadUploads::Batch::open() {
    if (open_ == nullptr) {
        open_ = std::make_shared<Shared>();
        open_->device = &uploads_.device_;
        open_->queue = uploads_.queue_;
    }
    return open_;
}

LoadUploads::Room LoadUploads::Batch::reserve(std::uint64_t bytes, Wait wait) {
    if (bytes == 0) return {};
    const std::uint64_t size = aligned(bytes);
    if (bytes_ != 0 && sent_.ended()) (void)submit();  // the card has nothing of this thread's to copy
    std::uint64_t turn = 0;
    std::optional<core::LoadWait> held;
    for (bool ask = false; !uploads_.admit(size, turn, wait, ask);) {
        if (ask) { uploads_.space_->ask(size); continue; }
        if (wait == Wait::No) return {};
        if (!held) held.emplace("room for the copies of a load");
        (void)submit();  // what this batch holds never keeps its own thread waiting
        uploads_.wait_for_room();
        if (!uploads_.device_.lost_reason().empty()) { uploads_.leave(turn); return {}; }
    }
    rhi::StagingPages::Range r = uploads_.pages_.take(uploads_.device_, size, "loader-staging");
    if (r.to == nullptr) {
        const std::lock_guard lock(uploads_.mutex_);
        uploads_.reserved_ -= size;
        uploads_.space_->sub(size);
        uploads_.room_.notify_all();
        return {};
    }
    (void)open();
    leases_.push_back(std::move(r.lease));
    bytes_ += size;
    return Room{r.to, r.buffer, r.offset, bytes};
}

rhi::CommandList* LoadUploads::Batch::list() {
    if (list_ != nullptr) return list_;
    {
        const std::lock_guard lock(uploads_.mutex_);
        if (!uploads_.spare_lists_.empty()) { list_ = uploads_.spare_lists_.back(); uploads_.spare_lists_.pop_back(); }
    }
    if (list_ == nullptr) list_ = uploads_.device_.create_command_list(uploads_.queue_, "loader-uploads");
    (void)open();
    if (list_ != nullptr) list_->begin(); else failed_ = true;
    return list_;
}

void LoadUploads::Batch::copy(const Room& from, rhi::BufferHandle to, std::uint64_t offset) {
    if (from.size == 0) return;
    if (rhi::CommandList* l = list(); l != nullptr) l->copy_buffer(from.buffer, from.offset, to, offset, from.size);
}

LoadUploads::Ticket LoadUploads::Batch::ticket() { return Ticket(open()); }

LoadUploads::Ticket LoadUploads::Batch::submit() {
    if (open_ == nullptr) return {};
    Sent s{std::exchange(open_, nullptr), std::exchange(list_, nullptr), std::exchange(leases_, {}), std::exchange(bytes_, 0)};
    const Ticket ticket(s.shared);
    sent_ = ticket;
    bool good = !std::exchange(failed_, false);
    if (s.list != nullptr) {
        s.list->end();
        rhi::CommandList* lists[] = {s.list};
        std::uint64_t value = 0;
        if (good) uploads_.wait_for_device();
        if (good && uploads_.device_.try_submit(uploads_.queue_, lists, value)) {
            s.shared->value.store(value, std::memory_order_release);
            s.shared->state.store(UploadState::Copying, std::memory_order_release);
            const std::lock_guard lock(uploads_.mutex_);
            uploads_.sent_.push_back(std::move(s));
            uploads_.room_.notify_all();
            return ticket;
        }
        good = false;
        uploads_.device_.destroy_command_list(s.list);
    }
    s.shared->state.store(good ? UploadState::Done : UploadState::Failed, std::memory_order_release);  // good: nothing was to copy
    const std::lock_guard lock(uploads_.mutex_);
    uploads_.reserved_ -= s.bytes;
    uploads_.space_->sub(s.bytes);
    if (!good) ++uploads_.stats_.failed_batches;
    uploads_.room_.notify_all();
    return ticket;
}

}  // namespace jage::renderer
