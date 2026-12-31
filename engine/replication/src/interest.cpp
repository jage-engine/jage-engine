// Interest: a hash grid over x and z, or a streamed world's chunks as dense buckets filled by a counting sort.
#include "jage/replication/interest.hpp"

#include <algorithm>
#include <cmath>

namespace jage::replication {
namespace {

// The grid cell of a coordinate, saturated so a far or non-finite one stays a defined int and a span of cells fits an int32.
std::int32_t cell_of(double v, double cell) noexcept {
    const double c = std::floor(v / cell);
    constexpr double kLimit = 536870912.0;
    if (!(c > -kLimit)) return -536870912;
    if (!(c < kLimit)) return 536870912;
    return static_cast<std::int32_t>(c);
}
schema::Vec3d world_pos_of(const InterestGhost& g) noexcept {
    return g.has_world_position ? g.world_position
                                : schema::Vec3d{static_cast<double>(g.position.x), static_cast<double>(g.position.y), static_cast<double>(g.position.z)};
}

}  // namespace

void Interest::use_grid(float cell_size) noexcept {
    kind_ = Kind::Grid;
    cell_ = cell_size > 0 ? cell_size : 64;
}

void Interest::use_world(const streaming::WorldIndex& index, std::uint32_t hops) {
    kind_ = Kind::Streaming;
    lookup_ = index.grid();
    grid_cells_ = index.grid_chunk_count();
    hops_ = hops;
    const std::uint32_t chunks = index.chunk_count();
    start_.assign(static_cast<std::size_t>(chunks) + 1, 0);
    members_.clear();
    outside_.clear();
    populated_ = 0;
    bounds_.clear();
    for (std::uint32_t c = grid_cells_; c < chunks; ++c) {
        const streaming::ChunkRecord& r = index.record(c);
        bounds_.insert(bounds_.end(), {r.min[0], r.min[1], r.min[2], r.max[0], r.max[1], r.max[2]});
    }
    overlay_start_.assign(1, 0);
    overlay_.clear();
    door_start_.assign(1, 0);
    doors_.clear();
    if (chunks != grid_cells_) {
        for (std::uint32_t c = 0; c < grid_cells_; ++c) {
            for (const std::uint32_t g : index.overlay(c)) overlay_.push_back(g);
            overlay_start_.push_back(static_cast<std::uint32_t>(overlay_.size()));
        }
    }
    beyond_.assign(index.graph_outside().begin(), index.graph_outside().end());
    bool any = false;
    for (std::uint32_t c = 0; c < chunks; ++c) {
        for (const streaming::Neighbour& n : index.explicit_neighbours(c))
            if (n.kind == static_cast<std::uint16_t>(streaming::PortalKind::Door)) { doors_.push_back(n.chunk); any = true; }
        door_start_.push_back(static_cast<std::uint32_t>(doors_.size()));
    }
    if (!any) door_start_.assign(1, 0);
    scratch_ = Scratch{};
}

std::uint32_t Interest::locate(const schema::Vec3& p) const noexcept {
    const std::uint32_t cell = lookup_.cell_of(static_cast<double>(p.x), static_cast<double>(p.z));
    const auto inside = [&](std::uint32_t g) {
        const float* b = &bounds_[static_cast<std::size_t>(g - grid_cells_) * 6];
        return p.x >= b[0] && p.x < b[3] && p.y >= b[1] && p.y < b[4] && p.z >= b[2] && p.z < b[5];
    };
    if (cell == streaming::kNoChunk) {
        for (const std::uint32_t g : beyond_) if (inside(g)) return g;
        return cell;
    }
    if (overlay_start_.size() > cell + 1)
        for (std::uint32_t i = overlay_start_[cell]; i < overlay_start_[cell + 1]; ++i) if (inside(overlay_[i])) return overlay_[i];
    return cell;
}

schema::Vec3 Interest::in_chunks(const schema::Vec3d& world) const noexcept {
    const schema::Vec3d p = frame_.from_world(world);
    return {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
}

std::size_t Interest::cells() const noexcept { return kind_ == Kind::Grid ? cells_.size() : populated_; }

void Interest::rebuild(std::span<const InterestGhost> ghosts) {
    if (kind_ == Kind::Grid) rebuild_grid(ghosts);
    else rebuild_chunks(ghosts);
}

void Interest::query(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out, Scratch& scratch) const {
    if (kind_ == Kind::Grid) {
        if (geodetic_) query_grid_3d({static_cast<double>(focus.x), static_cast<double>(focus.y), static_cast<double>(focus.z)}, static_cast<double>(radius), out);
        else query_grid(focus, radius, out);
    } else query_chunks(focus, radius, out, scratch);
}

void Interest::query_world(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out, Scratch& scratch) const {
    if (kind_ == Kind::Grid) {
        if (geodetic_) query_grid_3d(focus, radius, out);
        else query_grid_2d(focus, radius, out);
        return;
    }
    query_chunks(in_chunks(focus), static_cast<float>(radius), out, scratch);
}

void Interest::query_area_world(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const {
    if (kind_ == Kind::Grid) {
        if (geodetic_) query_grid_3d(focus, radius, out);
        else query_grid_2d(focus, radius, out);
        return;
    }
    query_area(in_chunks(focus), static_cast<float>(radius), out);
}

void Interest::rebuild_grid(std::span<const InterestGhost> ghosts) {
    sorted_.clear();
    cells_.clear();
    sorted_.reserve(ghosts.size());
    const double c = static_cast<double>(cell_);
    for (const InterestGhost& g : ghosts) {
        if (!g.placed) continue;
        const schema::Vec3d p = world_pos_of(g);
        const std::int32_t x = cell_of(p.x, c);
        const std::int32_t z = cell_of(p.z, c);
        if (geodetic_) {
            const std::int32_t y = cell_of(p.y, c);
            sorted_.emplace_back(key3(x, y, z), g);
        } else {
            sorted_.emplace_back(key(x, z), g);
        }
    }
    std::sort(sorted_.begin(), sorted_.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : a.second.slot < b.second.slot; });
    for (std::uint32_t i = 0; i < sorted_.size();) {
        std::uint32_t j = i;
        while (j < sorted_.size() && sorted_[j].first == sorted_[i].first) ++j;
        cells_.emplace(sorted_[i].first, std::make_pair(i, j - i));
        i = j;
    }
}

// Two passes over the ghosts and one over the chunks: count per chunk, prefix sums, place.
void Interest::rebuild_chunks(std::span<const InterestGhost> ghosts) {
    if (frame_.level()) {
        in_frame_.assign(ghosts.begin(), ghosts.end());
        for (InterestGhost& g : in_frame_) if (g.has_world_position) g.position = in_chunks(g.world_position);
        ghosts = in_frame_;
    }
    const std::size_t chunks = start_.size() - 1;
    std::fill(start_.begin(), start_.end(), 0);
    chunk_of_.resize(ghosts.size());
    outside_.clear();
    std::size_t inside = 0;
    for (std::size_t i = 0; i < ghosts.size(); ++i) {
        const InterestGhost& g = ghosts[i];
        const std::uint32_t c = g.placed ? locate(g.position) : streaming::kNoChunk;
        chunk_of_[i] = c;
        if (c == streaming::kNoChunk) {
            if (g.placed) outside_.push_back(g);
            continue;
        }
        ++start_[c + 1];
        ++inside;
    }
    populated_ = 0;
    for (std::size_t c = 0; c < chunks; ++c) {
        populated_ += start_[c + 1] != 0 ? 1u : 0u;
        start_[c + 1] += start_[c];
    }
    members_.resize(inside);
    for (std::size_t i = 0; i < ghosts.size(); ++i) {
        const std::uint32_t c = chunk_of_[i];
        if (c != streaming::kNoChunk) members_[start_[c]++] = ghosts[i];
    }
    // the placing pass moved each start to the next chunk's: shift back
    for (std::size_t c = chunks; c > 0; --c) start_[c] = start_[c - 1];
    start_[0] = 0;
}

void Interest::query_grid(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out) const {
    query_grid_2d({static_cast<double>(focus.x), static_cast<double>(focus.y), static_cast<double>(focus.z)}, static_cast<double>(radius), out);
}

void Interest::query_grid_2d(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const {
    if (radius < 0) {
        for (const auto& e : sorted_) out.push_back(e.second.slot);
        return;
    }
    const double r2 = radius * radius;
    const double c = static_cast<double>(cell_);
    const std::int32_t x0 = cell_of(focus.x - radius, c), x1 = cell_of(focus.x + radius, c);
    const std::int32_t z0 = cell_of(focus.z - radius, c), z1 = cell_of(focus.z + radius, c);
    // a radius wider than the populated cells walks the ghosts instead of empty cells
    const std::int64_t span_x = static_cast<std::int64_t>(x1) - x0 + 1, span_z = static_cast<std::int64_t>(z1) - z0 + 1, limit = static_cast<std::int64_t>(cells_.size()) * 4;
    if (span_x > limit || span_z > limit || span_x * span_z > limit) {
        for (const auto& e : sorted_) {
            const schema::Vec3d p = world_pos_of(e.second);
            const double dx = p.x - focus.x, dy = p.y - focus.y, dz = p.z - focus.z;
            if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(e.second.slot);
        }
        return;
    }
    for (std::int64_t x = x0; x <= x1; ++x)
        for (std::int64_t z = z0; z <= z1; ++z) {
            const auto it = cells_.find(key(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z)));
            if (it == cells_.end()) continue;
            for (std::uint32_t i = it->second.first; i < it->second.first + it->second.second; ++i) {
                const InterestGhost& g = sorted_[i].second;
                const schema::Vec3d p = world_pos_of(g);
                const double dx = p.x - focus.x, dy = p.y - focus.y, dz = p.z - focus.z;
                if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(g.slot);
            }
        }
}

void Interest::query_grid_3d(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const {
    if (radius < 0) {
        for (const auto& e : sorted_) out.push_back(e.second.slot);
        return;
    }
    const double r2 = radius * radius;
    const double c = static_cast<double>(cell_);
    const std::int32_t x0 = cell_of(focus.x - radius, c), x1 = cell_of(focus.x + radius, c);
    const std::int32_t y0 = cell_of(focus.y - radius, c), y1 = cell_of(focus.y + radius, c);
    const std::int32_t z0 = cell_of(focus.z - radius, c), z1 = cell_of(focus.z + radius, c);
    const std::int64_t sx = static_cast<std::int64_t>(x1) - x0 + 1;
    const std::int64_t sy = static_cast<std::int64_t>(y1) - y0 + 1;
    const std::int64_t sz = static_cast<std::int64_t>(z1) - z0 + 1;
    const std::int64_t limit = static_cast<std::int64_t>(cells_.size()) * 4;
    if (sx > limit || sy > limit || sz > limit || sx * sy > limit || sx * sy * sz > limit) {
        for (const auto& e : sorted_) {
            const schema::Vec3d p = world_pos_of(e.second);
            const double dx = p.x - focus.x, dy = p.y - focus.y, dz = p.z - focus.z;
            if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(e.second.slot);
        }
        return;
    }
    for (std::int64_t x = x0; x <= x1; ++x)
        for (std::int64_t y = y0; y <= y1; ++y)
            for (std::int64_t z = z0; z <= z1; ++z) {
                const auto it = cells_.find(key3(static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(z)));
                if (it == cells_.end()) continue;
                for (std::uint32_t i = it->second.first; i < it->second.first + it->second.second; ++i) {
                    const InterestGhost& g = sorted_[i].second;
                    const schema::Vec3d p = world_pos_of(g);
                    const double dx = p.x - focus.x, dy = p.y - focus.y, dz = p.z - focus.z;
                    if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(g.slot);
                }
            }
}

void Interest::query_area(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out) const {
    if (kind_ == Kind::Grid || radius < 0) {
        query(focus, radius, out);
        return;
    }
    const float r2 = radius * radius;
    auto test = [&](const InterestGhost& g) {
        const float dx = g.position.x - focus.x, dy = g.position.y - focus.y, dz = g.position.z - focus.z;
        if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(g.slot);
    };
    const double fx = static_cast<double>(focus.x), fz = static_cast<double>(focus.z), r = static_cast<double>(radius);
    const std::int64_t x0 = lookup_.unbounded(fx - r, lookup_.origin_x), x1 = lookup_.unbounded(fx + r, lookup_.origin_x);
    const std::int64_t z0 = lookup_.unbounded(fz - r, lookup_.origin_z), z1 = lookup_.unbounded(fz + r, lookup_.origin_z);
    if (lookup_.nx > 0 && lookup_.nz > 0 && x1 >= 0 && z1 >= 0 && x0 < lookup_.nx && z0 < lookup_.nz) {
        const auto cx0 = static_cast<std::uint32_t>(std::max<std::int64_t>(x0, 0)), cx1 = static_cast<std::uint32_t>(std::min<std::int64_t>(x1, lookup_.nx - 1));
        const auto cz0 = static_cast<std::uint32_t>(std::max<std::int64_t>(z0, 0)), cz1 = static_cast<std::uint32_t>(std::min<std::int64_t>(z1, lookup_.nz - 1));
        const auto nx = static_cast<std::uint32_t>(lookup_.nx);
        for (std::uint32_t z = cz0; z <= cz1; ++z)
            for (std::uint32_t i = start_[z * nx + cx0], end = start_[z * nx + cx1 + 1]; i < end; ++i) test(members_[i]);
    }
    // graph chunks (interiors, subways) by their bounds
    const std::size_t chunks = start_.empty() ? 0 : start_.size() - 1;
    for (std::size_t c = grid_cells_; c < chunks; ++c) {
        const float* b = &bounds_[(c - grid_cells_) * 6];
        if (focus.x + radius < b[0] || focus.x - radius > b[3] || focus.y + radius < b[1] || focus.y - radius > b[4] || focus.z + radius < b[2] || focus.z - radius > b[5]) continue;
        for (std::uint32_t m = start_[c]; m < start_[c + 1]; ++m) test(members_[m]);
    }
    for (const InterestGhost& g : outside_) test(g);
}

// Breadth first through doors from the chunks in frontier_, each chunk's members tested once.
void Interest::walk_doors(const schema::Vec3& focus, float r2, std::vector<std::uint32_t>& out, Scratch& s) const {
    for (std::uint32_t hop = 0; hop < hops_ && !s.frontier.empty(); ++hop) {
        s.next.clear();
        for (const std::uint32_t c : s.frontier)
            for (std::uint32_t i = door_start_[c]; i < door_start_[c + 1]; ++i) {
                const std::uint32_t to = doors_[i];
                if (s.stamp[to] == s.generation) continue;
                s.stamp[to] = s.generation;
                s.next.push_back(to);
                for (std::uint32_t m = start_[to]; m < start_[to + 1]; ++m) {
                    const InterestGhost& g = members_[m];
                    const float dx = g.position.x - focus.x, dy = g.position.y - focus.y, dz = g.position.z - focus.z;
                    if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(g.slot);
                }
            }
        s.frontier.swap(s.next);
    }
}

// The chunks the square around the focus touches, one contiguous member range per row of chunks, then the ghosts beyond the grid; from
// the square, or from the graph chunk holding the focus, the chunks through at most `hops` doors.
void Interest::query_chunks(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out, Scratch& s) const {
    if (radius < 0) {
        for (const InterestGhost& g : members_) out.push_back(g.slot);
        for (const InterestGhost& g : outside_) out.push_back(g.slot);
        return;
    }
    const float r2 = radius * radius;
    auto test = [&](const InterestGhost& g) {
        const float dx = g.position.x - focus.x, dy = g.position.y - focus.y, dz = g.position.z - focus.z;
        if (dx * dx + dy * dy + dz * dz <= r2) out.push_back(g.slot);
    };
    const bool doors = door_start_.size() > 1;
    if (doors && s.stamp.size() != start_.size() - 1) {
        s.stamp.assign(start_.size() - 1, 0);
        s.generation = 0;
    }
    if (doors && ++s.generation == 0) { std::fill(s.stamp.begin(), s.stamp.end(), 0); s.generation = 1; }
    if (doors) s.frontier.clear();
    // a focus inside a graph chunk sees that chunk, reached through a door or a teleporter, and the doors from it
    const bool graph = start_.size() - 1 > grid_cells_;
    if (const std::uint32_t at = graph ? locate(focus) : streaming::kNoChunk; at != streaming::kNoChunk && at >= grid_cells_) {
        for (std::uint32_t m = start_[at]; m < start_[at + 1]; ++m) test(members_[m]);
        if (!doors) return;
        s.stamp[at] = s.generation;
        s.frontier.push_back(at);
        walk_doors(focus, r2, out, s);
        return;
    }
    const double fx = static_cast<double>(focus.x), fz = static_cast<double>(focus.z), r = static_cast<double>(radius);
    const std::int64_t x0 = lookup_.unbounded(fx - r, lookup_.origin_x), x1 = lookup_.unbounded(fx + r, lookup_.origin_x);
    const std::int64_t z0 = lookup_.unbounded(fz - r, lookup_.origin_z), z1 = lookup_.unbounded(fz + r, lookup_.origin_z);
    if (lookup_.nx > 0 && lookup_.nz > 0 && x1 >= 0 && z1 >= 0 && x0 < lookup_.nx && z0 < lookup_.nz) {
        const auto cx0 = static_cast<std::uint32_t>(std::max<std::int64_t>(x0, 0)), cx1 = static_cast<std::uint32_t>(std::min<std::int64_t>(x1, lookup_.nx - 1));
        const auto cz0 = static_cast<std::uint32_t>(std::max<std::int64_t>(z0, 0)), cz1 = static_cast<std::uint32_t>(std::min<std::int64_t>(z1, lookup_.nz - 1));
        const auto nx = static_cast<std::uint32_t>(lookup_.nx);
        for (std::uint32_t z = cz0; z <= cz1; ++z)
            for (std::uint32_t i = start_[z * nx + cx0], end = start_[z * nx + cx1 + 1]; i < end; ++i) test(members_[i]);
        if (doors)
            for (std::uint32_t z = cz0; z <= cz1; ++z)
                for (std::uint32_t x = cx0; x <= cx1; ++x) {
                    const std::uint32_t c = z * nx + x;
                    s.stamp[c] = s.generation;
                    if (door_start_[c] != door_start_[c + 1]) s.frontier.push_back(c);
                }
    }
    for (const InterestGhost& g : outside_) test(g);
    if (doors) walk_doors(focus, r2, out, s);
}

}  // namespace jage::replication
