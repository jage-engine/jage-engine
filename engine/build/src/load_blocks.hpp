#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/patch.hpp"

namespace jage::build::detail {

[[nodiscard]] bool release_order(std::string_view path, ChunkIndex& index, std::string& error);

struct Users {
    std::vector<std::uint64_t> bits;
    bool insert(std::size_t id);
    bool merge(const Users& other);
    [[nodiscard]] bool contains(std::size_t id) const;
    [[nodiscard]] std::uint64_t count() const;
    [[nodiscard]] std::uint64_t common(const Users& other) const;
    [[nodiscard]] bool empty() const { return bits.empty(); }
    bool operator<(const Users& other) const { return bits < other.bits; }
};

struct Need {
    Users users;
    std::size_t order = SIZE_MAX;
    bool start = false;
    void include(const Need& other);
};

struct LoadUses {
    std::map<std::string, Need> items, files;
    std::map<std::string, std::vector<std::string>> edges;
    std::map<std::string, std::vector<long>> document_refs;
    std::map<std::string, std::set<std::string>> roots;
    std::map<std::string, std::size_t> ids;
    std::size_t next = 1;
    void root(const std::string& item, const std::string& user);
    void name(const std::string& owner, const std::string& item);
    void spread();
    void file(const std::string& path, const std::string& item);
};

[[nodiscard]] BlockReport measure_blocks(const LoadUses& uses, const core::json::Array& content,
                                         const std::vector<std::vector<PackEntry>>& entries, const std::set<std::int64_t>& whole);

struct BlockSource {
    std::string path, hash;
    std::uint64_t stored;
    Need need;
    std::uint64_t head = 0;
};

struct Placement {
    std::size_t source;
    std::uint32_t block;
    std::uint64_t offset;
    std::size_t part;
};

struct BlockLayout {
    std::uint64_t chunk, page, align_from, limit;
};

struct Slot {
    std::size_t part;
    std::uint32_t block;
    std::uint64_t offset, stored;
};
using Previous = std::map<std::string, Slot>;
[[nodiscard]] Previous previous_order(const ChunkIndex& index, const std::string& pack);
[[nodiscard]] std::string order_key(const std::vector<BlockSource>& sources, const Previous& previous);
[[nodiscard]] std::vector<Placement> place_blocks(std::vector<BlockSource> sources, const Previous& previous, const BlockLayout& layout);

}  // namespace jage::build::detail
