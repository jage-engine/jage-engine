#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/commands.hpp"

// Background disk write queue ordered per chunk/path: an error on one chunk never stalls unrelated chunks.
namespace jage::editor {

class WritesBehind {
public:
    static constexpr std::size_t kMaxQueuedBytes = std::size_t{256} << 20;

    struct Step {
        std::uint64_t id = 0;
        std::string world;
        std::vector<std::string> paths;   // project-relative file paths
        std::vector<std::string> chunks;  // conflict keys (chunk folders or non-chunk file paths)
        std::size_t bytes = 0;
        std::function<bool(std::string& error, bool& outside, std::vector<std::string>& changed_paths)> run;
        std::function<void()> on_cancel;
    };

    struct Failure {
        std::uint64_t id = 0;
        std::string world, reason;
        bool outside = false;
        std::vector<std::string> paths, chunks, changed_paths;
    };

    enum class CancelResult : std::uint8_t { NotFound, Cancelled, Conflict };

    explicit WritesBehind(std::string_view what) : queue_(std::make_shared<Queue>()) { queue_->what = what; }
    ~WritesBehind();
    WritesBehind(const WritesBehind&) = delete;
    WritesBehind& operator=(const WritesBehind&) = delete;

    std::uint64_t add(Step step);
    [[nodiscard]] bool settle(std::string_view scope, std::string& error, bool retry_failed = true);
    [[nodiscard]] bool settle_chunks(std::span<const std::string> chunks, std::span<const std::string> paths, std::string& error, bool retry_failed = true);
    void wait_running(std::string_view scope);

    [[nodiscard]] CancelResult cancel_step(std::uint64_t id, std::function<void()>& out_cancel);
    [[nodiscard]] bool finish_step(std::uint64_t id, std::function<void()>& out_cancel);
    [[nodiscard]] std::vector<std::uint64_t> give_up_scope(std::string_view scope, std::vector<std::function<void()>>& cancels);

    [[nodiscard]] bool has_failures() const noexcept { return queue_->failed_count.load(std::memory_order_acquire) != 0; }
    [[nodiscard]] bool idle(std::string_view scope = {}) const;
    [[nodiscard]] bool contains(std::uint64_t id) const;
    [[nodiscard]] bool holds(std::string_view path) const;
    [[nodiscard]] bool failed_outside(std::string_view path) const;
    [[nodiscard]] bool failed_for(std::span<const std::string> chunks, std::span<const std::string> paths, std::string& reason) const;
    [[nodiscard]] bool failed_chunk(std::string_view chunk, std::string& reason) const;
    [[nodiscard]] std::vector<Failure> failures(std::string_view scope = {}) const;
    [[nodiscard]] std::vector<std::uint64_t> pending_ids(std::string_view scope = {}) const;

private:
    struct Item {
        Step step;
        CallerMarks caller;
        std::string failure;
        bool outside = false;
        std::vector<std::string> changed_paths;
        bool running = false;
        bool reported = false;
    };
    struct Queue {
        std::mutex mutex;
        std::condition_variable moved;
        std::deque<Item> steps;
        std::string what;
        std::uint64_t next_id = 1;
        std::atomic<std::size_t> failed_count{0};
        bool draining = false;
    };
    static bool of_scope(std::string_view scope, std::string_view world) noexcept;
    static bool overlaps(const Step& a, const Step& b) noexcept;
    static bool overlaps_keys(const Step& a, std::span<const std::string> chunks, std::span<const std::string> paths) noexcept;
    static void sync_failed_count(Queue& q) noexcept;
    static std::vector<bool> blocking_closure(const Queue& q, const std::function<bool(const Item&)>& match);
    static bool run_next(Queue& q, std::unique_lock<std::mutex>& lock, const std::function<bool(const Item&)>& match);
    [[nodiscard]] bool settle_matching(const std::function<bool(const Item&)>& match, std::string& error, bool retry_failed);
    static void drain(Queue& q);
    static void start(const std::shared_ptr<Queue>& q);
    std::shared_ptr<Queue> queue_;
};

}  // namespace jage::editor
