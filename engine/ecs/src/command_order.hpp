#pragma once
// Internal to engine/ecs: command buffer playback order, shared by World::playback and the hash.
#include <algorithm>
#include <cstdint>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// Every buffer's segments by key, then worker slot and recording order.
struct CommandOrder {
    struct Ref { CommandKey key; std::uint32_t slot; std::uint32_t segment; };
    static void collect(const World& w, std::vector<Ref>& out) {
        out.clear();
        for (std::size_t b = 0; b < w.buffers_.size(); ++b) {
            const CommandBuffer& buf = *w.buffers_[b];
            for (std::size_t i = 0; i < buf.segments_.size(); ++i) out.push_back(Ref{buf.segments_[i].key, static_cast<std::uint32_t>(b), static_cast<std::uint32_t>(i)});
        }
        std::sort(out.begin(), out.end(), [](const Ref& a, const Ref& b) {
            if (a.key != b.key) return a.key < b.key;
            if (a.slot != b.slot) return a.slot < b.slot;
            return a.segment < b.segment;
        });
    }
    static std::uint32_t end(const CommandBuffer& b, std::uint32_t segment) {
        return segment + 1 < b.segments_.size() ? b.segments_[segment + 1].first : static_cast<std::uint32_t>(b.ops_.size());
    }
    // a Set record's bytes: in the buffer's data, or an owned block for a value with buffers
    static const std::uint8_t* value(const CommandBuffer& b JAGE_LIFETIMEBOUND, const CommandBuffer::Record& r) {
        return r.flag ? b.owned_[r.data_offset].bytes.get() : b.data_.data() + r.data_offset;
    }
};

}  // namespace jage::ecs
