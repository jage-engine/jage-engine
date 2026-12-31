#pragma once
#include <algorithm>
#include <array>
#include <memory>
#include <vector>

#include "jage/net/link.hpp"

namespace jage::net::testing {

class LoadHub {
    struct Datagram {
        Address from;
        std::size_t size = 0;
        std::array<std::uint8_t, kMaxDatagram> bytes;
    };
    struct Mailbox {
        std::unique_ptr<Datagram[]> packets;
        std::size_t head = 0, count = 0, capacity = 0;
    };
    std::vector<Mailbox> boxes_;
public:
    explicit LoadHub(std::size_t clients) : boxes_(clients + 1) {
        for (std::size_t i = 0; i < boxes_.size(); ++i) {
            boxes_[i].capacity = i == 0 ? clients * 64 : 64;
            boxes_[i].packets = std::make_unique_for_overwrite<Datagram[]>(boxes_[i].capacity);
        }
    }
    bool send(std::size_t from, std::size_t to, std::span<const std::uint8_t> bytes) {
        if (to >= boxes_.size() || bytes.size() > kMaxDatagram) return false;
        Mailbox& box = boxes_[to];
        if (box.count == box.capacity) return false;
        Datagram& packet = box.packets[(box.head + box.count++) % box.capacity];
        packet.from = Address::local(from + 1);
        packet.size = bytes.size();
        std::copy(bytes.begin(), bytes.end(), packet.bytes.begin());
        return true;
    }
    std::ptrdiff_t receive(std::size_t to, Address& from, std::span<std::uint8_t> bytes) {
        Mailbox& box = boxes_[to];
        if (box.count == 0) return 0;
        Datagram& packet = box.packets[box.head];
        box.head = (box.head + 1) % box.capacity;
        --box.count;
        if (packet.size > bytes.size()) return -1;
        from = packet.from;
        std::copy_n(packet.bytes.begin(), packet.size, bytes.begin());
        return static_cast<std::ptrdiff_t>(packet.size);
    }
};

class LoadLink final : public Link {
    LoadHub& hub_;
    std::size_t index_;
public:
    LoadLink(LoadHub& hub, std::size_t index) : hub_(hub), index_(index) {}
    bool send(const Address& to, std::span<const std::uint8_t> bytes) override {
        for (std::size_t i = 0; i < 101; ++i)
            if (to == Address::local(i + 1)) return hub_.send(index_, i, bytes);
        return false;
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override { return hub_.receive(index_, from, out); }
    [[nodiscard]] Address local_address() const override { return Address::local(index_ + 1); }
};

}  // namespace jage::net::testing
