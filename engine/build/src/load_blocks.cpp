#include "load_blocks.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <deque>
#include <tuple>

namespace jage::build::detail {

bool Users::insert(std::size_t id) {
    if (contains(id)) return false;
    if (bits.size() <= id / 64) bits.resize(id / 64 + 1);
    bits[id / 64] |= std::uint64_t{1} << (id % 64);
    return true;
}

bool Users::merge(const Users& other) {
    if (bits.size() < other.bits.size()) bits.resize(other.bits.size());
    bool changed = false;
    for (std::size_t i = 0; i < other.bits.size(); ++i) {
        const auto before = bits[i];
        bits[i] |= other.bits[i];
        changed |= bits[i] != before;
    }
    return changed;
}

bool Users::contains(std::size_t id) const {
    return id / 64 < bits.size() && (bits[id / 64] & (std::uint64_t{1} << (id % 64))) != 0;
}

std::uint64_t Users::count() const {
    std::uint64_t n = 0;
    for (auto word : bits) n += static_cast<std::uint64_t>(std::popcount(word));
    return n;
}

std::uint64_t Users::common(const Users& other) const {
    std::uint64_t n = 0;
    const auto length = std::min(bits.size(), other.bits.size());
    for (std::size_t i = 0; i < length; ++i) n += static_cast<std::uint64_t>(std::popcount(bits[i] & other.bits[i]));
    return n;
}

void LoadUses::root(const std::string& item, const std::string& user) {
    roots[user].insert(item);
    items.try_emplace(item);
}

void Need::include(const Need& other) {
    users.merge(other.users);
    order = std::min(order, other.order);
    start = start || other.start;
}

void LoadUses::name(const std::string& owner, const std::string& item) {
    auto& need = items[item];
    if (need.order == SIZE_MAX) need.order = next++;
    edges[owner].push_back(item);
}

void LoadUses::spread() {
    ids.clear();
    roots.try_emplace("common");
    for (const auto& [user, keys] : roots) ids.emplace(user, ids.size());
    for (auto& [item, need] : items) need.users.bits.clear();
    std::deque<std::string> pending;
    std::set<std::string> queued;
    const auto enqueue = [&](const std::string& item) {
        if (queued.insert(item).second) pending.push_back(item);
    };
    for (bool fallback : {false, true}) {
        std::set<std::string> unclaimed;
        if (fallback) for (const auto& [item, need] : items) if (need.users.empty()) unclaimed.insert(item);
        for (const auto& [user, keys] : roots) {
            const bool optional = user.starts_with("prefab:") || user.starts_with("sequence:") || user.starts_with("localization:");
            if (optional != fallback) continue;
            for (const auto& key : keys) {
                auto& users = items[key].users;
                if ((!optional || unclaimed.contains(key)) && users.insert(ids.at(user))) enqueue(key);
            }
        }
        while (!pending.empty()) {
            const auto key = std::move(pending.front());
            pending.pop_front();
            queued.erase(key);
            const auto found = edges.find(key);
            if (found == edges.end()) continue;
            const auto& from = items.at(key).users;
            for (const auto& target : found->second) {
                auto& to = items[target].users;
                if (target != key && to.merge(from)) enqueue(target);
            }
        }
    }
}

void LoadUses::file(const std::string& path, const std::string& item) {
    files[path].include(items[item]);
}

Previous previous_order(const ChunkIndex& index, const std::string& pack) {
    Previous result;
    for (const ContentRef& c : index.content) {
        std::string_view name = platform::file_name(c.pack);
        if (!name.ends_with(".jagepack") || !name.starts_with(pack)) continue;
        name.remove_suffix(std::string_view(".jagepack").size());
        if (name.size() < pack.size()) continue;
        name.remove_prefix(pack.size());
        std::size_t part = 1;
        if (!name.empty()) {
            if (!name.starts_with('-')) continue;
            const auto n = std::from_chars(name.data() + 1, name.data() + name.size(), part);
            if (n.ec != std::errc{} || n.ptr != name.data() + name.size() || part < 2) continue;
        }
        result.emplace(c.path, Slot{part, c.block, c.offset, c.stored});
    }
    return result;
}

std::string order_key(const std::vector<BlockSource>& sources, const Previous& previous) {
    core::Sha256Stream key;
    const auto text = [&](const std::string& s) { key.update(std::to_string(s.size()) + ":" + s); };
    std::vector<std::size_t> ranks;
    Users active;
    for (const auto& source : sources) {
        ranks.push_back(source.need.order);
        active.merge(source.need.users);
    }
    std::ranges::sort(ranks);
    const auto each = [](const Users& users, auto visit) {
        for (std::size_t i = 0; i < users.bits.size(); ++i)
            for (auto bits = users.bits[i]; bits; bits &= bits - 1)
                visit(i * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
    };
    std::vector<std::size_t> local(active.bits.size() * 64);
    std::size_t next = 0;
    each(active, [&](std::size_t id) { local[id] = next++; });
    for (const auto& s : sources) {
        text(s.path);
        text(std::to_string(std::lower_bound(ranks.begin(), ranks.end(), s.need.order) - ranks.begin()));
        text(s.need.start ? "1" : "0");
        Users users;
        each(s.need.users, [&](std::size_t id) { users.insert(local[id]); });
        text(std::to_string(users.bits.size()));
        for (const auto word : users.bits) text(std::to_string(word));
    }
    key.update(previous.empty() ? "release" : "release 2");
    for (const auto& [path, slot] : previous) {
        text(path);
        text(std::to_string(slot.part) + "/" + std::to_string(slot.block) + "/" + std::to_string(slot.offset) + "/" + std::to_string(slot.stored));
    }
    return key.finish().hex();
}

namespace {
constexpr std::uint64_t kJoinBelow = 4 * kVerifyChunk, kLimit = 8 * kMiB;

struct Group {
    Users users;
    std::vector<std::size_t> members;
    std::uint64_t bytes = 0, user_count = 0;
    std::size_t part = 0;
    std::uint32_t block = 0;
};

void join_small(std::span<Group> groups) {
    for (auto& group : groups) group.user_count = group.users.count();
    for (auto& group : groups) {
        if (group.block || group.members.empty() || group.bytes >= kJoinBelow) continue;
        Group* best = nullptr;
        std::uint64_t hits = 0, count = 1;
        for (auto& other : groups) {
            if (&other == &group || other.members.empty() || other.bytes > kLimit - group.bytes) continue;
            if (2 * std::min(group.user_count, other.user_count) < std::max(group.user_count, other.user_count)) continue;
            const auto common = group.users.common(other.users);
            const auto total = group.user_count + other.user_count - common;
            if (!common || 2 * common < total) continue;
            if (!best || common * count > hits * total) {
                best = &other;
                hits = common;
                count = total;
            }
        }
        if (!best) continue;
        best->members.insert(best->members.end(), group.members.begin(), group.members.end());
        best->users.merge(group.users);
        best->user_count = best->users.count();
        best->bytes += group.bytes;
        group.members.clear();
    }
}

// Measure in the writer's order. Saved offsets already include the head region.
std::vector<Placement> place_with_heads(const std::vector<Group>& groups, const std::vector<BlockSource>& sources,
                                        const std::map<std::size_t, Slot>& saved, const BlockLayout& layout,
                                        std::uint32_t next, const std::set<std::uint32_t>& occupied) {
    struct Row { const Group* group; std::size_t source; std::uint64_t floor; };
    std::vector<Row> rows;
    for (const auto& group : groups) for (const auto id : group.members)
        rows.push_back({&group, id, group.block ? saved.at(id).offset : 0});
    std::vector<Placement> order;
    order.reserve(rows.size());
    const auto place = [&](std::uint64_t& cursor, std::uint64_t size) {
        const auto offset = package_offset(cursor, size, layout.page, layout.align_from);
        cursor = offset + size;
        if (package_aligns(size, layout.page, layout.align_from)) cursor = pack_table_offset(cursor, layout.page);
        return offset;
    };
    std::size_t part = 0;
    for (std::size_t first = 0; first < rows.size();) {
        part = std::max(part + 1, rows[first].group->part);
        const auto fit = [&](std::size_t count, bool write) {
            const auto batch = std::span(rows).subspan(first, count);
            std::map<Users, std::vector<std::uint64_t>> heads;
            std::size_t entries = count;
            bool extra = false;
            for (const auto& row : batch) {
                if (row.group->part > part) return false;
                const auto& item = sources[row.source];
                if (!item.head) continue;
                if (!row.group->block && batch.front().group->block) {
                    if (!heads.empty() && item.need.users < heads.rbegin()->first) return false;
                    extra = true;
                }
                heads[item.need.users].push_back(item.head);
                ++entries;
            }
            std::uint64_t cursor = 0;
            for (const auto& set : heads) for (const auto bytes : set.second) place(cursor, bytes);
            if (extra && cursor > batch.front().floor) return false;
            std::uint64_t start = 0;
            const Group* group = nullptr;
            std::uint32_t block = 0;
            for (const auto& row : batch) {
                if (row.group->part == part && row.floor <= layout.limit) cursor = std::max(cursor, row.floor);
                const auto size = sources[row.source].stored;
                const auto offset = place(cursor, size);
                if (!write) continue;
                if (group != row.group || offset + size - start > kLimit) {
                    block = group != row.group && row.group->part == part ? row.group->block : 0;
                    if (!block) {
                        do { ++next; } while (!next || occupied.contains(next));
                        block = next;
                    }
                    group = row.group;
                    start = offset;
                }
                order.push_back({row.source, block, offset, part});
            }
            const auto table = pack_table_offset(cursor, layout.chunk, layout.page);
            return table + pack_table_bytes(entries, table) + 64 <= layout.limit;
        };
        if (rows[first].floor && !fit(1, false)) rows[first].floor = 0;
        // Probe only as far as the part can grow, then keep the longest fitting prefix.
        const auto remaining = rows.size() - first;
        std::size_t low = 1, high = std::min<std::size_t>(remaining, 2);
        while (low < high && fit(high, false)) {
            low = high;
            high = std::min(remaining, 2 * high);
        }
        while (low + 1 < high) {
            const auto mid = low + (high - low) / 2;
            if (fit(mid, false)) low = mid;
            else high = mid;
        }
        (void)fit(low, true);
        first += low;
    }
    return order;
}

}  // namespace

std::vector<Placement> place_blocks(std::vector<BlockSource> sources, const Previous& previous, const BlockLayout& layout) {
    std::map<std::string, std::size_t> by_hash;
    std::vector<std::size_t> unique;
    std::map<std::size_t, Slot> saved;
    std::uint32_t next = 0;
    std::set<std::uint32_t> occupied;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const auto [it, first] = by_hash.emplace(sources[i].hash, i);
        const auto id = it->second;
        if (first) unique.push_back(i);
        else sources[id].need.include(sources[i].need);
        if (const auto old = previous.find(sources[i].path); old != previous.end()) saved.emplace(id, old->second);
    }
    const auto needed = [&](std::size_t a, std::size_t b) {
        const Need& x = sources[a].need;
        const Need& y = sources[b].need;
        if (x.start != y.start) return x.start;
        return std::tie(x.order, a) < std::tie(y.order, b);
    };
    std::ranges::sort(unique, needed);
    using Id = std::pair<std::size_t, std::uint32_t>;
    std::map<Id, Group> kept;
    std::map<Id, std::uint64_t> ends;
    for (const auto& [path, slot] : previous) {
        auto& end = ends[{slot.part, slot.block}];
        end = std::max(end, slot.offset + slot.stored);
        occupied.insert(slot.block);
        next = std::max(next, slot.block);
    }
    const auto fresh = [&] {
        do { ++next; } while (!next || occupied.contains(next));
        return next;
    };
    // A release without blocks keeps its physical order. Only neighbours with the same users share a block.
    std::vector<std::size_t> physical;
    if (occupied.contains(0)) for (const auto& [id, slot] : saved) physical.push_back(id);
    std::ranges::sort(physical, [&](std::size_t a, std::size_t b) {
        const auto& x = saved.at(a);
        const auto& y = saved.at(b);
        return std::tie(x.part, x.offset, a) < std::tie(y.part, y.offset, b);
    });
    std::size_t last = SIZE_MAX;
    for (const auto id : physical) {
        auto& slot = saved.at(id);
        if (slot.block) { last = SIZE_MAX; continue; }
        const bool same = last != SIZE_MAX && saved.at(last).part == slot.part && sources[last].need.users.bits == sources[id].need.users.bits;
        slot.block = same ? saved.at(last).block : fresh();
        last = id;
    }
    struct Reservation { std::size_t count = 0; std::uint64_t end = 0; };
    std::map<std::size_t, Reservation> reserved;
    for (const auto& [id, slot] : saved) {
        auto& file = reserved[slot.part];
        ++file.count;
        file.end = std::max(file.end, slot.offset + sources[id].stored);
        auto& group = kept[{slot.part, slot.block}];
        group.part = slot.part;
        group.block = slot.block;
        group.members.push_back(id);
        group.bytes += sources[id].stored;
        const auto& users = sources[id].need.users;
        group.users.merge(users);
    }
    std::vector<Group> groups;
    const bool headed = std::ranges::any_of(sources, [](const auto& source) { return source.head != 0; });
    std::map<Users, std::size_t> tail;
    for (auto& [key, group] : kept) {
        if (!headed) for (const auto id : group.members) tail[sources[id].need.users] = groups.size();
        groups.push_back(std::move(group));
    }
    for (const auto id : unique) {
        if (saved.contains(id)) continue;
        const auto& s = sources[id];
        const auto at = tail.find(s.need.users);
        if (at == tail.end() || s.stored > kLimit || groups[at->second].bytes > kLimit - s.stored) {
            tail[s.need.users] = groups.size();
            groups.emplace_back().users = s.need.users;
        }
        auto& group = groups[tail.at(s.need.users)];
        group.members.push_back(id);
        group.bytes += s.stored;
    }
    join_small(std::span(groups).subspan(headed ? kept.size() : 0));
    std::erase_if(groups, [](const Group& group) { return group.members.empty(); });
    for (auto& group : groups) {
        std::ranges::sort(group.members, [&](std::size_t a, std::size_t b) {
            const auto x = saved.find(a), y = saved.find(b);
            if (x == saved.end() && y == saved.end()) return needed(a, b);
            if (x == saved.end() || y == saved.end()) return x != saved.end();
            return std::tie(x->second.offset, a) < std::tie(y->second.offset, b);
        });
    }
    std::ranges::sort(groups, [&](const Group& a, const Group& b) {
        if (!a.block && !b.block) return needed(a.members.front(), b.members.front());
        if (!a.block || !b.block) return a.block != 0;
        return std::tie(a.part, saved.at(a.members.front()).offset, a.block) < std::tie(b.part, saved.at(b.members.front()).offset, b.block);
    });

    if (headed) return place_with_heads(groups, sources, saved, layout, next, occupied);
    std::vector<Placement> order;
    std::size_t part = 1, count = 0;
    std::uint64_t cursor = 0;
    const auto fits = [&](std::uint64_t end, std::size_t rows) {
        if (end > layout.limit) return false;
        const auto table = pack_table_offset(end, layout.chunk, layout.page);
        return table <= layout.limit && pack_table_bytes(rows, table) + 64 <= layout.limit - table;
    };
    for (std::size_t g = 0; g < groups.size(); ++g) {
        const auto& group = groups[g];
        const bool followed = group.block && g + 1 < groups.size() && groups[g + 1].part == group.part;
        const auto boundary = followed ? saved.at(groups[g + 1].members.front()).offset : layout.limit;
        Group spill;
        auto block = group.block;
        std::uint64_t start = 0;
        bool first = true;
        if (group.part > part) { part = group.part; count = 0; cursor = 0; }
        for (const auto id : group.members) {
            const auto size = sources[id].stored;
            const auto prior = saved.find(id);
            const auto floor = prior != saved.end() ? prior->second.offset : ends[{group.part, group.block}];
            const auto place = [&](std::uint64_t from) {
                const auto offset = package_offset(from, size, layout.page, layout.align_from);
                const auto end = offset + size;
                return std::pair{offset, package_aligns(size, layout.page, layout.align_from) ? pack_table_offset(end, layout.page) : end};
            };
            auto [offset, end] = place(part == group.part && floor <= layout.limit ? std::max(floor, cursor) : cursor);
            if (group.block && prior == saved.end()) {
                auto& file = reserved[group.part];
                if (!spill.members.empty() || end > boundary || offset + size - start > kLimit ||
                    !fits(std::max(file.end, end), file.count + 1)) {
                    spill.members.push_back(id);
                    continue;
                }
                ++file.count;
                file.end = std::max(file.end, end);
            }
            if (!fits(end, count + 1)) {
                if (count) {
                    ++part;
                    count = 0;
                    block = 0;
                    first = true;
                }
                std::tie(offset, end) = place(0);
            }
            if (!first && offset + size - start > kLimit) { block = 0; first = true; }
            if (first) {
                start = offset;
                if (!block) block = fresh();
                first = false;
            }
            order.push_back({id, block, offset, part});
            ++count;
            cursor = end;
        }
        if (!spill.members.empty()) groups.push_back(std::move(spill));
    }
    return order;
}

}  // namespace jage::build::detail
namespace jage::build {

core::json::Value BlockReport::json() const {
    using namespace core::json;
    Object sets;
    for (const auto& [name, set] : by_set) {
        const double share = set.whole ? static_cast<double>(set.bytes) / static_cast<double>(set.whole) : 0;
        sets.emplace_back(name, Value(Object{{"count", Value(set.count)}, {"bytes", Value(set.bytes)}, {"body_bytes", Value(set.whole)}, {"share", Value(share)}}));
    }
    Object reasons;
    for (const auto& [reason, n] : omitted) reasons.emplace_back(reason, Value(n));
    return Value(Object{{"sets", Value(std::move(sets))}, {"heads", Value(heads)}, {"head_blocks", Value(head_blocks)}, {"head_bytes", Value(head_bytes)}, {"omitted", Value(std::move(reasons))},
                        {"count", Value(count)}, {"min_bytes", Value(smallest)}, {"max_bytes", Value(largest)},
                        {"reads_before", Value(before)}, {"reads_after", Value(after)}, {"needed_bytes", Value(needed)}, {"extra_bytes", Value(extra)},
                        {"summary", Value(text())}});
}

std::string BlockReport::text() const {
    std::string notes;
    for (const auto& [reason, n] : omitted) notes += ", " + std::to_string(n) + " " + reason;
    return std::to_string(head_blocks) + " head blocks (" + std::to_string(heads) + " parts, " + std::to_string(head_bytes) + " bytes" + notes + "), " +
           std::to_string(count) + " blocks, " + std::to_string(smallest) + " to " + std::to_string(largest) + " bytes, largest start " +
           std::to_string(before) + " to " + std::to_string(after) + " reads, " + std::to_string(needed) + " bytes needed, " + std::to_string(extra) + " extra";
}

}  // namespace jage::build

namespace jage::build::detail {

BlockReport measure_blocks(const LoadUses& uses, const core::json::Array& content,
                           const std::vector<std::vector<PackEntry>>& entries, const std::set<std::int64_t>& whole) {
    std::vector<std::map<std::string, Need>> needs(entries.size());
    std::vector<std::size_t> starts{SIZE_MAX};
    for (const auto& [user, id] : uses.ids) if (user.starts_with("scene:")) starts.push_back(id);
    const auto common = uses.ids.at("common");
    for (const auto& file : content) {
        const auto pack = file.find("pack")->as_int();
        if (pack < 0 || static_cast<std::size_t>(pack) >= entries.size()) continue;
        auto& need = needs[static_cast<std::size_t>(pack)][file.find("hash")->as_string()];
        if (const auto it = uses.files.find(file.find("path")->as_string()); it != uses.files.end()) need.include(it->second);
        if (whole.contains(pack)) need.users.insert(common);
    }
    BlockReport report;
    std::map<std::size_t, BlockReport> totals;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        std::map<std::uint32_t, std::vector<PackEntry>> groups;
        for (const auto& e : entries[i]) groups[e.block].push_back(e);
        for (auto& [id, parts] : groups) {
            std::ranges::sort(parts, {}, &PackEntry::offset);
            const auto offset = parts.front().offset;
            const auto size = parts.back().offset + parts.back().stored - offset;
            const PackBlock block{offset, size, parts};
            if (!report.count || size < report.smallest) report.smallest = size;
            report.largest = std::max(report.largest, size);
            ++report.count;
            std::vector<const Need*> by_part;
            for (const auto& part : parts) by_part.push_back(&needs[i][part.hash.hex()]);
            std::vector<std::uint8_t> wanted(parts.size());
            for (const auto& start : starts) {
                auto& row = totals[start];
                for (std::size_t k = 0; k < parts.size(); ++k) {
                    const Need& need = *by_part[k];
                    wanted[k] = need.users.contains(common) || (start == SIZE_MAX ? need.start : need.users.contains(start));
                    if (!wanted[k] || !parts[k].stored) continue;
                    ++row.before;
                    row.needed += parts[k].stored;
                }
                for (const auto& range : block.ranges(wanted)) {
                    ++row.after;
                    row.extra += range.size;
                }
            }
        }
    }
    for (const auto& [start, row] : totals) {
        if (std::tie(row.before, row.needed) <= std::tie(report.before, report.needed)) continue;
        report.before = row.before;
        report.after = row.after;
        report.needed = row.needed;
        report.extra = row.extra - row.needed;
    }
    return report;
}

}  // namespace jage::build::detail
