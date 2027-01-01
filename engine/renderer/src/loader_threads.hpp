#pragma once
// The loader threads of a renderer: each finishes parts beside the frame, with an upload batch of its own (manual 15, "Loader threads").
// source: own, manual 15 "Loader threads"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/jobs/load_width.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/thread.hpp"
#include "jage/renderer/load_uploads.hpp"

namespace jage::renderer {
using jobs::LoadWidth;

// What the streams of a renderer share: one loads what several want, and what several use stays until the last lets go. Any thread.
class LoadClaims {
public:
    using Claim = std::shared_ptr<const void>;
    // The claim on `id` with this content, its holder's until it lets go; none where `other` names somebody's, or the use of a stream that has it `bound`.
    [[nodiscard]] Claim ask(std::uint64_t id, const core::Sha256& content, std::weak_ptr<const void>& other, bool& bound);
    // A use of the bound asset, `loaded` by the holder of its claim, and whether any stream still has one.
    [[nodiscard]] Claim use(std::uint64_t id, bool loaded);
    [[nodiscard]] bool used(std::uint64_t id) const;

private:
    struct Open { core::Sha256 content, used; std::weak_ptr<const void> loads, uses; };
    Open& open(std::uint64_t id);  // under the mutex
    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, Open> open_;
    std::size_t sweep_at_ = 1024;
};

class LoaderThreads {
public:
    // `batch`: none on a device whose objects belong to its own thread. The work keeps no lock and no other part while it reserves.
    using Work = std::function<void(LoadUploads::Batch* batch, LoadUploads::Wait wait)>;
    // Beside: a person sees the frames, which go first. Covered: nothing moves on the screen.
    enum class Pace : std::uint8_t { Beside, Covered };

    explicit LoaderThreads(rhi::Device& device);
    ~LoaderThreads();  // everything queued ran
    LoaderThreads(const LoaderThreads&) = delete;
    LoaderThreads& operator=(const LoaderThreads&) = delete;

    struct Detail {
        std::uint8_t priority;
        double height;
        bool operator==(const Detail&) const = default;
        [[nodiscard]] bool moved(Detail other) const {
            return priority != other.priority || height > 2 * other.height || other.height > 2 * height;
        }
    };
    // The reads of one chunk, whose documents name files that are asked for together. Under the loaders' mutex once a loader read one of them.
    struct Gather {
        std::size_t left = 0, ended = 0;  // still to come, and ended since its files were last asked for
        std::size_t files = 0;            // those that wait in the queue
        std::uint32_t asks = 0;
    };
    using Gathers = std::vector<std::shared_ptr<Gather>>;
    // One of these reads, of every chunk that wants it: from its place in the stream's queue to its end or until nobody wants it any more.
    class Coming {
    public:
        Coming() = default;
        explicit Coming(LoaderThreads& loaders) : loaders_(&loaders) {}
        Coming(Coming&& o) noexcept : loaders_(std::exchange(o.loaders_, nullptr)), of_(std::move(o.of_)), begun_(std::exchange(o.begun_, false)) {}
        Coming& operator=(Coming&& o) noexcept;
        ~Coming() { end(); }
        void join(LoaderThreads& loaders, std::shared_ptr<Gather> of) { loaders_ = &loaders; ++of->left; of_.push_back(std::move(of)); }
        [[nodiscard]] const Gathers& of() const noexcept { return of_; }
        void begin();  // a document that names files is being read, or a loader is about to take one: parts may sleep for its files
        void rest();   // it has to wait itself, and no part sleeps for it
        void end();
    private:
        LoaderThreads* loaders_ = nullptr;
        Gathers of_;
        bool begun_ = false;
    };
    // Any thread. Ordinary parts in arrival order, then finer levels by the view that wants them. With `of`, files wait for more of these chunks'.
    void run(const void* part, Work work, std::vector<std::string> files = {}, std::optional<Detail> detail = {}, const std::atomic<bool>* wanted = nullptr, Gathers of = {});
    void also(const void* part, const Gathers& of);  // another asset waits for a queued part: its files wait no longer than that one's would
    void open(const Gathers& of);                    // what these chunks gathered goes now
    // The frame collects changes from the mesh and texture stores before taking the queue lock.
    void rank(const void* part, Detail detail) { ranks_[part] = detail; }
    void apply_ranks();
    // A thread waits for it: it goes ahead of every queued one.
    void first(const void* part);
    [[nodiscard]] std::size_t queue_width();  // no inline work on a frame
    [[nodiscard]] std::size_t width();        // how many work at once now, 0 without a thread
    static constexpr std::uint64_t kTogether = 64, kSmallBytes = 8ull << 20;  // files of one ask on any number of loaders, and their bytes
    static constexpr std::uint32_t kAtOnce = 2;  // reads of a chunk that wait for nothing: a loader the system stops does not hold up its first picture
    struct Ahead {
        std::uint64_t bytes = 0, files = 0;
        [[nodiscard]] std::uint64_t reach() const { return std::max(files, kTogether); }
    };
    [[nodiscard]] Ahead ahead();              // how much is asked of the disk before a part reads it
    // platform::read_ahead_files for so much: more files than `most.files` only while they are small.
    static std::size_t ask(std::span<const std::string> files, Ahead most, std::span<std::uint64_t> asked);
    [[nodiscard]] const std::shared_ptr<LoadRoom>& room() const noexcept { return room_; }  // what bounds the bytes of everything that loads
    void pace(Pace p);
    [[nodiscard]] LoadUploads* uploads() const noexcept { return uploads_.get(); }  // null on a device whose objects belong to its own thread
    void wait(const LoadUploads::Ticket& ticket);  // until its copies ended, a batch not submitted yet waited for
    [[nodiscard]] LoadClaims& claims() noexcept { return claims_; }

    // While one lives, its thread waits for parts: the loaders run at its priority and keep nothing back.
    class Hurry {
    public:
        explicit Hurry(LoaderThreads& threads);
        ~Hurry();
        Hurry(const Hurry&) = delete;
        Hurry& operator=(const Hurry&) = delete;
    private:
        LoaderThreads& threads_;
        std::vector<platform::PriorityLoan> loans_;
    };

private:
    struct Item {
        const void* part = nullptr;
        Work work;
        bool first = false;
        std::vector<std::string> files;  // not asked for yet
        std::uint64_t serial = 0;
        std::uint64_t ahead = 0;         // its bytes of `ahead_`
        platform::CallMarks marks;       // with folder_time what a job takes along
        std::uint64_t folder_time = 0;
        std::optional<Detail> detail;
        const std::atomic<bool>* wanted = nullptr;
        Gathers of;                      // until its files are asked for
        bool out = false;                // an ask for its files has not returned yet
        bool going = false;              // and no other loader takes it before
    };
    struct Lane {
        LoaderThreads* owner = nullptr;
        platform::ThreadHandle thread;
        std::uint64_t ref = 0;           // under the mutex: names the thread for a loan, 0 until it runs
    };
    static void lane_main(void* arg);
    [[nodiscard]] bool part_due() const;  // under the mutex
    [[nodiscard]] static bool due(const Gather& of);   // under the mutex: what it gathered waits no longer
    [[nodiscard]] bool waits(const Item& item) const;  // under the mutex: for more files of its chunks, or for the ask that holds it
    void let_go(Item& item);                           // under the mutex: it waits no longer
    [[nodiscard]] std::size_t next() const;            // under the mutex: the part for a free loader, the queue's size without one
    static void run_item(Item& item, LoadUploads::Batch* batch);
    std::unordered_map<const void*, Detail> ranks_;
    static bool before(const Item& a, const Item& b);
    void insert(Item item);              // under the mutex
    void start_lanes();                  // under the mutex
    bool ask_ahead(std::unique_lock<std::mutex>& lock, std::size_t taken);  // lets go of the mutex while it asks; false: it asked for nothing
    void submit(LoadUploads::Batch& batch);

    const std::shared_ptr<LoadRoom> room_;
    std::unique_ptr<LoadUploads> uploads_;
    LoadClaims claims_;
    std::mutex mutex_;
    std::condition_variable wake_, submitted_;
    std::deque<Item> queue_;
    std::vector<std::unique_ptr<Lane>> lanes_;
    LoadWidth width_;                       // under the mutex
    std::size_t working_ = 0;
    std::uint64_t serial_ = 0, ahead_ = 0;  // asked for and its part not finished
    std::size_t not_asked_ = 0;             // files of the queue
    std::size_t waiting_ = 0;               // of them, those of parts with `of`
    std::size_t documents_ = 0;             // that are being read, and the loaders about to take one
    bool asking_ = false;
    std::uint32_t hurries_ = 0;
    Pace pace_ = Pace::Beside;
    bool started_ = false, stop_ = false;
};

}  // namespace jage::renderer
