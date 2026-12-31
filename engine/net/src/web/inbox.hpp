#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
#include <unordered_map>

#include "jage/net/link.hpp"

namespace jage::net {

struct Inbound {
    jage::net::Address from;
    std::uint64_t session = 0;
    std::uint16_t size = 0;
    std::array<std::uint8_t, jage::net::kMaxDatagram> bytes{};
};

// Datagrams from every session of a link, in arrival order, at most `limit` per session.
class Inbox {
public:
    void configure(std::uint32_t limit) {
        std::lock_guard lock(mutex_);
        limit_ = std::max<std::uint32_t>(limit, 1);
    }
    [[nodiscard]] bool push(std::uint64_t session, const jage::net::Address& from, std::span<const std::uint8_t> d) {
        std::lock_guard lock(mutex_);
        std::uint32_t& queued = per_session_[session];
        if (queued >= limit_) return false;
        ++queued;
        queue_.emplace_back();
        Inbound& in = queue_.back();
        in.from = from;
        in.session = session;
        in.size = static_cast<std::uint16_t>(d.size());
        std::copy_n(d.begin(), d.size(), in.bytes.begin());
        return true;
    }
    // The next datagram, 0 when none waits. One longer than `out` is dropped, as a UDP datagram would be.
    [[nodiscard]] std::ptrdiff_t pop(jage::net::Address& from, std::span<std::uint8_t> out) {
        std::lock_guard lock(mutex_);
        while (!queue_.empty()) {
            const Inbound& in = queue_.front();
            if (const auto it = per_session_.find(in.session); it != per_session_.end() && --it->second == 0) per_session_.erase(it);
            const std::size_t n = in.size;
            if (n <= out.size()) {
                from = in.from;
                std::memcpy(out.data(), in.bytes.data(), n);
                queue_.pop_front();
                return static_cast<std::ptrdiff_t>(n);
            }
            queue_.pop_front();
        }
        return 0;
    }
    void clear() {
        std::lock_guard lock(mutex_);
        queue_.clear();
        per_session_.clear();
    }
private:
    std::mutex mutex_;
    std::deque<Inbound> queue_;
    std::unordered_map<std::uint64_t, std::uint32_t> per_session_;
    std::uint32_t limit_ = 128;
};

}  // namespace jage::net
