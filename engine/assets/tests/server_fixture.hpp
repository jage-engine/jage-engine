#pragma once
// A cache server running in-process on a free loopback port, for the tests.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/cache_server.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

namespace jage::assets::testing {

// The longest a test waits for a loopback answer, shared with the net tests (jage/test/network.hpp; the longest stall measured on the shared runner is about 11 s, manual 02).
using jage::test::kNetworkBudgetMs;

// A client whose waits are the test budget.
[[nodiscard]] inline CacheServerClient patient(CacheServerClient client) {
    client.connect_timeout_ms = kNetworkBudgetMs;
    client.request_timeout_ms = kNetworkBudgetMs;
    return client;
}

// The text of a cache-server.txt that names the server and gives both waits the budget.
[[nodiscard]] inline std::string cache_server_file(const std::string& url) {
    return url + "\nconnect-timeout " + std::to_string(kNetworkBudgetMs) + "\nrequest-timeout " + std::to_string(kNetworkBudgetMs) + "\n";
}

class RunningServer {
public:
    RunningServer() = default;
    RunningServer(const RunningServer&) = delete;
    RunningServer& operator=(const RunningServer&) = delete;
    ~RunningServer() { stop(); }
    // `hold` keeps the accept loop back until release(): a server that answers late.
    [[nodiscard]] bool start(const CacheServerConfig& config, bool hold = false) {
        std::string error;
        CacheServerConfig tuned = config;
        if (tuned.head_timeout_ms == CacheServerConfig{}.head_timeout_ms) tuned.head_timeout_ms = kNetworkBudgetMs;
        if (tuned.idle_timeout_ms == CacheServerConfig{}.idle_timeout_ms) tuned.idle_timeout_ms = kNetworkBudgetMs;
        if (!server_.start(tuned, "127.0.0.1", 0, error)) { std::printf("    cache server: %s\n", error.c_str()); return false; }
        held_.store(hold);
        thread_ = std::make_unique<jage::test::Thread>([this] {
            while (held_.load() && !stop_.load()) platform::sleep_ns(5000000);
            server_.serve(stop_);
        });
        return true;
    }
    void release() { held_.store(false); }
    void stop() {
        stop_.store(true);
        if (thread_) { thread_->join(); thread_.reset(); }
    }
    [[nodiscard]] std::string url() const { return std::string(server_.secure() ? "https://127.0.0.1:" : "http://127.0.0.1:") + std::to_string(server_.port()); }
    [[nodiscard]] CacheServer& server() noexcept { return server_; }
private:
    CacheServer server_;
    std::atomic<bool> stop_{false}, held_{false};
    std::unique_ptr<jage::test::Thread> thread_;
};

}  // namespace jage::assets::testing
