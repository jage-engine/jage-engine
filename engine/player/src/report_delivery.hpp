#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"

namespace jage::telemetry {

[[nodiscard]] std::string receipt();
[[nodiscard]] bool forget_reports();

class Delivery {
public:
    Delivery(std::string url, std::string zone, std::string token);
    ~Delivery();
    Delivery(const Delivery&) = delete;
    Delivery& operator=(const Delivery&) = delete;

    [[nodiscard]] bool start(std::string_view build = {}, std::string_view crash = {}, std::string_view crash_build = {});
    [[nodiscard]] bool enqueue(std::string body);
    [[nodiscard]] std::uint32_t pending();
    void issue(std::string_view kind, std::string message);
    void heartbeat();
    void finish();

private:
    struct Item {
        std::string body, file;
        std::int64_t created;
    };
    void restore();
    void run();
    void issue_locked(std::string_view kind, std::string message, std::string_view build);
    void keep_locked(std::string_view kind, std::string message, std::string_view build);
    void discard(const Item& item);

    const std::string url_, zone_, root_;
    std::string token_;
    platform::FileLock owner_;
    platform::ThreadHandle thread_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Item> queue_;
    std::deque<std::pair<std::int64_t, std::string>> recent_;
    std::int64_t pulse_ = 0, stall_seconds_ = 30;
    bool stopping_ = false;
};

}  // namespace jage::telemetry
