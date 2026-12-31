#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "load_blocks.hpp"
#include "jage/assets/load_head.hpp"

namespace jage::build::detail {

template<class Block>
class HeadCache {
    using Key = std::pair<std::size_t, std::uint32_t>;
    struct Slot {
        Key key{};
        std::shared_ptr<const Block> data;
        std::uint64_t used = 0;
    };
    std::array<Slot, 4> slots_{};
    std::uint64_t clock_ = 0;
    std::mutex mutex_;

public:
    std::shared_ptr<const Block> find(Key key) {
        const std::lock_guard lock(mutex_);
        for (auto& slot : slots_) if (slot.data && slot.key == key) {
            slot.used = ++clock_;
            return slot.data;
        }
        return {};
    }

    void keep(Key key, std::shared_ptr<const Block> block) {
        const std::lock_guard lock(mutex_);
        auto slot = std::ranges::find(slots_, key, &Slot::key);
        if (slot == slots_.end()) slot = std::ranges::min_element(slots_, {}, &Slot::used);
        *slot = {key, std::move(block), ++clock_};
    }
};

struct LoadHeads {
    std::map<std::string, std::vector<std::uint8_t>> files;
    BlockReport report;
    struct Size { std::uint32_t block; std::uint64_t head, body, offset; };
    std::vector<std::map<std::string, Size>> sizes;

    void count(const Pack& pack, std::uint64_t& stored) {
        auto& table = sizes.emplace_back();
        for (const auto& entry : pack.entries()) {
            const auto* head = pack.head(entry);
            table[entry.hash.hex()] = {head ? head->block : 0, head ? head->stored : 0, entry.stored, head ? head->offset : 0};
        }
        std::set<std::uint32_t> blocks;
        for (const auto& entry : pack.entries()) if (const auto* head = pack.head(entry)) {
            ++report.heads;
            stored += head->stored;
            if (blocks.insert(head->block).second) {
                ++report.head_blocks;
                report.head_bytes += pack.block(*head).size;
            }
        }
    }

    void publish(BlockReport& out, const LoadUses& uses, const core::json::Array& content) {
        std::map<std::size_t, std::string> names;
        for (const auto& [name, index] : uses.ids) names.emplace(index, name);
        std::map<std::size_t, std::set<std::pair<std::size_t, std::string>>> seen;
        std::map<std::size_t, std::set<std::pair<std::size_t, std::uint32_t>>> blocks;
        for (const auto& file : content) {
            if (!file.find("pack") || !file.find("path") || !file.find("hash")) continue;
            const auto it = uses.files.find(file.find("path")->as_string());
            const auto i = static_cast<std::size_t>(file.find("pack")->as_int());
            if (it == uses.files.end() || i >= sizes.size()) continue;
            const auto& hash = file.find("hash")->as_string();
            const auto item = sizes[i].find(hash);
            if (item == sizes[i].end()) continue;
            const auto& part = item->second;
            for (const auto& [id, name] : names) {
                if (!it->second.users.contains(id) || !seen[id].emplace(i, hash).second) continue;
                auto& set = out.by_set[name];
                set.whole += part.body;
                set.bytes += part.head;
                if (part.block && blocks[id].emplace(i, part.block).second) ++set.count;
            }
        }
        out.head_blocks = report.head_blocks;
        out.heads = report.heads;
        out.head_bytes = report.head_bytes;
        out.omitted = std::move(report.omitted);
    }
};

struct PartHeads {
    std::vector<PackageInput> rows;
    std::set<std::uint32_t> used;
    std::uint32_t number = 0;
    std::map<Users, std::vector<std::size_t>> sets;
    std::uint64_t cursor = 0, first = 0;

    explicit PartHeads(std::span<const Placement> order) {
        for (const auto& p : order) used.insert(p.block);
        rows.reserve(order.size());
    }

    void add(PackageInput& body, std::span<const std::uint8_t> bytes, const Users& users) {
        if (bytes.empty()) return;
        sets[users].push_back(rows.size());
        rows.push_back({core::sha256(bytes), bytes, Compression::None});
        body.head = &rows.back();
    }

    void place(const BlockLayout& layout, bool sealed) {
        for (const auto& set : sets) {
            bool begin = true;
            for (const auto index : set.second) {
                auto& row = rows[index];
                const auto size = row.plain.size() + (sealed ? 16u : 0u);
                const auto offset = package_offset(cursor, size, layout.page, layout.align_from);
                if (begin || offset + size - first > 8 * 1024 * 1024) {
                    do { ++number; } while (used.contains(number));
                    first = offset;
                    begin = false;
                }
                cursor = offset + size;
                if (package_aligns(size, layout.page, layout.align_from)) cursor = pack_table_offset(cursor, layout.page);
                row.block = number;
            }
        }
    }
};

}  // namespace jage::build::detail
