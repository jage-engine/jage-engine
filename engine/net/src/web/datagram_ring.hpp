#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

#include "jage/net/link.hpp"

namespace jage::net {

// A fixed queue of transport datagrams in arrival order; a full one takes no more. Its owner locks.
class DatagramRing {
public:
    explicit DatagramRing(std::size_t capacity) : slots_(std::make_unique<Slot[]>(capacity)), capacity_(capacity) {}
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    bool push(std::span<const std::uint8_t> datagram) noexcept {
        if (count_ == capacity_ || datagram.empty() || datagram.size() > jage::net::kMaxDatagram) return false;
        Slot& s = slots_[(first_ + count_++) % capacity_];
        s.size = static_cast<std::uint16_t>(datagram.size());
        std::memcpy(s.bytes.data(), datagram.data(), datagram.size());
        return true;
    }
    // The bytes of the oldest datagram, cut to `out`; 0 when none waits.
    std::size_t pop(std::span<std::uint8_t> out) noexcept {
        if (count_ == 0) return 0;
        const Slot& s = slots_[first_];
        const std::size_t n = s.size < out.size() ? s.size : out.size();
        std::memcpy(out.data(), s.bytes.data(), n);
        first_ = (first_ + 1) % capacity_;
        --count_;
        return n;
    }
private:
    struct Slot {
        std::uint16_t size = 0;
        std::array<std::uint8_t, jage::net::kMaxDatagram> bytes{};
    };
    std::unique_ptr<Slot[]> slots_;
    std::size_t capacity_, first_ = 0, count_ = 0;
};

}  // namespace jage::net
