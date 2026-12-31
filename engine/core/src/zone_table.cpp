#include "jage/core/zone_table.hpp"

#include <algorithm>
#include <cmath>

namespace jage::core {

bool ZoneTable::add(const Capture& capture, std::uint64_t first, std::uint64_t end) {
    return accumulate(capture, first, end, false);
}

bool ZoneTable::accumulate(const Capture& capture, std::uint64_t first, std::uint64_t end, bool incremental) {
    if (end <= first) return true;
    const std::uint64_t n = end - first;
    const std::uint64_t base = incremental ? 0 : frames_;
    frames_ = std::max(frames_, base + n);
    std::map<std::uint32_t, std::vector<const Zone*>> threads;
    for (const Zone& z : capture.zones) threads[z.thread].push_back(&z);
    bool complete = first >= capture.zones_complete_from;
    struct Open { const Zone* zone; std::string path; std::uint64_t frame; };
    for (auto& [thread, zones] : threads) {
        // a full ring whose oldest zone is of a wanted frame may have dropped older zones of it
        if (!incremental && zones.size() >= kZonesPerThread && zones.front()->frame >= first) complete = false;
        // a ring holds its zones in the order they ended: backwards, a parent comes before its children and a later sibling before an earlier one
        std::vector<Open> stack;
        for (auto it = zones.rbegin(); it != zones.rend(); ++it) {
            const Zone* z = *it;
            while (!stack.empty() && stack.back().zone->depth >= z->depth) stack.pop_back();
            const bool child = !stack.empty() && stack.back().zone->depth + 1 == z->depth;
            Open o{z, child ? stack.back().path + "/" + std::string(z->name) : std::string(z->name), child ? stack.back().frame : z->frame};
            if (o.frame >= first && o.frame < end) {
                Entry& e = entries_[o.path];
                if (e.totals.empty()) {
                    e.subsystem = std::string(z->subsystem);
                    e.depth = static_cast<std::uint32_t>(std::count(o.path.begin(), o.path.end(), '/'));
                }
                e.totals.resize(static_cast<std::size_t>(frames_), 0);
                e.totals[static_cast<std::size_t>(base + (o.frame - first))] += z->end - z->start;
                ++e.calls;
            }
            stack.push_back(std::move(o));
        }
    }
    for (auto& [path, e] : entries_) e.totals.resize(static_cast<std::size_t>(frames_), 0);
    return complete;
}

std::vector<ZoneRow> ZoneTable::rows() const {
    std::vector<ZoneRow> out;
    std::map<std::string, std::size_t> index;
    for (const auto& [path, e] : entries_) {
        ZoneRow r;
        r.path = path;
        r.subsystem = e.subsystem;
        r.depth = e.depth;
        std::vector<std::int64_t> sorted = e.totals;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0;
        for (const std::int64_t t : sorted) sum += static_cast<double>(t);
        const std::size_t count = sorted.size();
        // nearest rank
        const auto rank = [&](double q) { return static_cast<double>(sorted[std::min(count - 1, static_cast<std::size_t>(std::max(1.0, std::ceil(q * static_cast<double>(count)))) - 1)]); };
        r.mean_ns = count != 0 ? sum / static_cast<double>(count) : 0;
        r.p50_ns = count != 0 ? rank(0.5) : 0;
        r.p99_ns = count != 0 ? rank(0.99) : 0;
        r.self_ns = r.mean_ns;
        r.calls_per_frame = frames_ != 0 ? static_cast<double>(e.calls) / static_cast<double>(frames_) : 0;
        index[path] = out.size();
        out.push_back(std::move(r));
    }
    for (const ZoneRow& r : out) {
        const std::size_t slash = r.path.rfind('/');
        if (slash == std::string::npos) continue;
        const auto parent = index.find(r.path.substr(0, slash));
        if (parent == index.end()) continue;
        out[parent->second].self_ns -= r.mean_ns;
        out[parent->second].leaf = false;
    }
    return out;
}

json::Value ZoneTable::totals_ms(std::uint64_t first, std::uint64_t end) const {
    json::Object totals;
    if (first < end && end <= frames_) {
        for (const auto& [path, entry] : entries_) {
            double ns = 0;
            for (auto i = first; i < end; ++i) ns += static_cast<double>(entry.totals[static_cast<std::size_t>(i)]);
            if (ns > 0) totals.emplace_back(path, json::Value(ns / 1e6));
        }
    }
    return json::Value(std::move(totals));
}

json::Value ZoneTable::to_json() const {
    json::Array rows;
    for (const ZoneRow& r : this->rows()) {
        json::Object o;
        o.emplace_back("path", json::Value(r.path));
        o.emplace_back("subsystem", json::Value(r.subsystem));
        o.emplace_back("depth", json::Value(static_cast<std::int64_t>(r.depth)));
        o.emplace_back("mean_ms", json::Value(r.mean_ns / 1e6));
        o.emplace_back("p50_ms", json::Value(r.p50_ns / 1e6));
        o.emplace_back("p99_ms", json::Value(r.p99_ns / 1e6));
        o.emplace_back("self_ms", json::Value(r.self_ns / 1e6));
        o.emplace_back("calls_per_frame", json::Value(r.calls_per_frame));
        o.emplace_back("leaf", json::Value(r.leaf));
        rows.emplace_back(std::move(o));
    }
    return json::Value(std::move(rows));
}

}  // namespace jage::core
