// Heightfield layers and their regions (manual 47, "The bake").
#include <algorithm>
#include <cstdlib>

#include "recast.hpp"

namespace jage::navigation::detail {
namespace {

constexpr std::uint32_t kNone = ~0u;
constexpr std::size_t kNeighbours = 16;  // a region keeps its first 16 neighbours, as Recast's does: more would change which regions join
constexpr std::size_t kOpen = 64;        // regions waiting in the flood, as Recast's
constexpr int kHeightRange = 255;        // a layer's heights are bytes

// A set of region ids.
struct Regions {
    std::vector<std::uint64_t> words;
    void add(std::uint32_t r) {
        if (words.size() <= r / 64) words.resize(r / 64 + 1, 0);
        words[r / 64] |= std::uint64_t{1} << (r % 64);
    }
    void add(const Regions& o) {
        if (words.size() < o.words.size()) words.resize(o.words.size(), 0);
        for (std::size_t i = 0; i < o.words.size(); ++i) words[i] |= o.words[i];
    }
    [[nodiscard]] bool has(std::uint32_t r) const { return r / 64 < words.size() && ((words[r / 64] >> (r % 64)) & 1u) != 0; }
    [[nodiscard]] bool meets(const Regions& o) const {
        for (std::size_t i = 0, n = std::min(words.size(), o.words.size()); i < n; ++i)
            if ((words[i] & o.words[i]) != 0) return true;
        return false;
    }
};

struct Region {
    Regions over;                          // regions it cannot share a layer with
    std::vector<std::uint32_t> neighbours;
    int ymin = 0xffff, ymax = 0;
    std::uint32_t layer = kNone;
    bool base = false;                     // the region its layer grew from: it holds the whole layer's overlaps and heights
};

int neighbour_span(const rcCompactHeightfield& chf, const rcCompactSpan& s, int x, int y, int dir) {
    return static_cast<int>(chf.cells[x + rcGetDirOffsetX(dir) + (y + rcGetDirOffsetY(dir)) * chf.width].index) + rcGetCon(s, dir);
}

// Row by row: a run of connected spans joins the region below it when that is its only neighbour and it is that region's only run.
std::uint32_t partition(const rcCompactHeightfield& chf, int border, std::vector<std::uint32_t>& region) {
    struct Range {
        int low, high;

        bool include(Range other) {
            const int a = std::min(low, other.low), b = std::max(high, other.high);
            if (b - a >= kHeightRange) return false;
            low = a;
            high = b;
            return true;
        }
    };
    struct Sweep {
        Range heights;
        std::uint32_t samples = 0, id = 0, below = kNone;
    };
    std::vector<Sweep> sweeps;
    std::vector<std::uint32_t> touched;  // by region: the row's spans over it
    std::vector<Range> ranges;
    for (int y = border; y < chf.height - border; ++y) {
        sweeps.clear();
        touched.assign(ranges.size(), 0);
        for (int x = border; x < chf.width - border; ++x) {
            const rcCompactCell& c = chf.cells[x + y * chf.width];
            for (std::uint32_t i = c.index, end = c.index + c.count; i < end; ++i) {
                if (chf.areas[i] == RC_NULL_AREA) continue;
                const rcCompactSpan& s = chf.spans[i];
                std::uint32_t id = kNone;
                if (rcGetCon(s, 0) != RC_NOT_CONNECTED) {
                    const auto left = static_cast<std::size_t>(neighbour_span(chf, s, x, y, 0));
                    if (chf.areas[left] != RC_NULL_AREA) id = region[left];
                }
                const Range point{s.y, s.y};
                if (id == kNone || !sweeps[id].heights.include(point)) {
                    id = static_cast<std::uint32_t>(sweeps.size());
                    sweeps.push_back(Sweep{point});
                }
                if (rcGetCon(s, 3) != RC_NOT_CONNECTED) {
                    const std::uint32_t below = region[static_cast<std::size_t>(neighbour_span(chf, s, x, y, 3))];
                    if (below != kNone) {
                        Sweep& w = sweeps[id];
                        if (w.samples == 0) w.below = below;
                        if (w.below == below) {
                            ++w.samples;
                            ++touched[below];
                        } else {
                            w.below = kNone;
                        }
                    }
                }
                region[i] = id;
            }
        }
        for (Sweep& w : sweeps) {
            if (w.below != kNone && touched[w.below] == w.samples && ranges[w.below].include(w.heights)) {
                w.id = w.below;
            } else {
                w.id = static_cast<std::uint32_t>(ranges.size());
                ranges.push_back(w.heights);
            }
        }
        for (int x = border; x < chf.width - border; ++x) {
            const rcCompactCell& c = chf.cells[x + y * chf.width];
            for (std::uint32_t i = c.index, end = c.index + c.count; i < end; ++i)
                if (region[i] != kNone) region[i] = sweeps[region[i]].id;
        }
    }
    return static_cast<std::uint32_t>(ranges.size());
}

// Each region's heights, its neighbours and the regions it shares a column with.
void relate(const rcCompactHeightfield& chf, const std::vector<std::uint32_t>& region, std::vector<Region>& regions) {
    struct Entry {
        std::uint32_t here;
        std::uint32_t across[2] = {kNone, kNone};
    };
    std::vector<Entry> column;
    const auto separate = [&](std::uint32_t a, std::uint32_t b) {
        if (a == b) return;
        regions[a].over.add(b);
        regions[b].over.add(a);
    };
    for (int y = 0; y < chf.height; ++y)
        for (int x = 0; x < chf.width; ++x) {
            const rcCompactCell& c = chf.cells[x + y * chf.width];
            column.clear();
            for (std::uint32_t i = c.index, end = c.index + c.count; i < end; ++i) {
                if (region[i] == kNone) continue;
                const rcCompactSpan& s = chf.spans[i];
                Region& r = regions[region[i]];
                r.ymin = std::min(r.ymin, static_cast<int>(s.y));
                r.ymax = std::max(r.ymax, static_cast<int>(s.y));
                auto& entry = column.emplace_back(Entry{region[i]});
                for (int dir = 0; dir < 4; ++dir) {
                    if (rcGetCon(s, dir) == RC_NOT_CONNECTED) continue;
                    const std::uint32_t o = region[static_cast<std::size_t>(neighbour_span(chf, s, x, y, dir))];
                    if (o == kNone || o == region[i]) continue;
                    if (dir == 1 || dir == 2) entry.across[dir - 1] = o;
                    if (r.neighbours.size() < kNeighbours && std::find(r.neighbours.begin(), r.neighbours.end(), o) == r.neighbours.end()) r.neighbours.push_back(o);
                }
            }
            for (std::size_t i = 0; i < column.size(); ++i)
                for (std::size_t j = i + 1; j < column.size(); ++j) {
                    const auto &a = column[i], &b = column[j];
                    separate(a.here, b.here);
                    // TileCache matches portal edges in plan. Opposite portals on stacked decks need separate layers.
                    for (int dir = 0; dir < 2; ++dir) {
                        if (a.across[dir] == kNone || b.across[dir] == kNone) continue;
                        separate(a.here, b.across[dir]);
                        separate(b.here, a.across[dir]);
                    }
                }
        }
}

// Floods from each region over neighbours that do not overlap its layer, then joins layers close in height that do not overlap.
std::uint32_t assign_layers(std::vector<Region>& regions, int merge_height) {
    const auto count = static_cast<std::uint32_t>(regions.size());
    std::vector<Regions> members;  // by layer
    std::vector<std::uint32_t> open;
    for (std::uint32_t i = 0; i < count; ++i) {
        Region& root = regions[i];
        if (root.layer != kNone) continue;
        const auto layer = static_cast<std::uint32_t>(members.size());
        members.emplace_back();
        members[layer].add(i);
        root.layer = layer;
        root.base = true;
        open.assign(1, i);
        while (!open.empty()) {
            const std::uint32_t at = open.front();
            open.erase(open.begin());
            for (const std::uint32_t n : regions[at].neighbours) {
                Region& next = regions[n];
                if (next.layer != kNone || root.over.has(n)) continue;
                if (std::max(root.ymax, next.ymax) - std::min(root.ymin, next.ymin) >= kHeightRange || open.size() >= kOpen) continue;
                open.push_back(n);
                next.layer = layer;
                members[layer].add(n);
                root.over.add(next.over);
                root.ymin = std::min(root.ymin, next.ymin);
                root.ymax = std::max(root.ymax, next.ymax);
            }
        }
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        Region& into = regions[i];
        if (!into.base) continue;
        for (;;) {
            std::uint32_t old = kNone;
            for (std::uint32_t j = 0; j < count && old == kNone; ++j) {
                const Region& r = regions[j];
                if (i == j || !r.base || into.ymin > r.ymax + merge_height || into.ymax + merge_height < r.ymin) continue;
                if (std::max(into.ymax, r.ymax) - std::min(into.ymin, r.ymin) >= kHeightRange) continue;
                if (!into.over.meets(members[r.layer])) old = r.layer;
            }
            if (old == kNone) break;
            for (Region& r : regions) {
                if (r.layer != old) continue;
                r.base = false;
                r.layer = into.layer;
                into.over.add(r.over);
                into.ymin = std::min(into.ymin, r.ymin);
                into.ymax = std::max(into.ymax, r.ymax);
            }
            members[into.layer].add(members[old]);
            members[old] = Regions{};
        }
    }
    // the layers left, numbered in their order
    std::vector<std::uint32_t> number(members.size(), kNone);
    for (const Region& r : regions) number[r.layer] = 0;
    std::uint32_t layers = 0;
    for (std::uint32_t& n : number)
        if (n != kNone) n = layers++;
    for (Region& r : regions) r.layer = number[r.layer];
    return layers;
}

// One connected step in a layer's grid, as Detour's region builder sees it: the same area, no more than `climb` apart.
bool joined(const LayerGrid& g, std::size_t a, std::size_t b, int climb) {
    return g.areas[a] == g.areas[b] && std::abs(static_cast<int>(g.heights[a]) - static_cast<int>(g.heights[b])) <= climb;
}

}  // namespace

std::vector<LayerGrid> build_layers(const rcCompactHeightfield& chf, int border, int walkable_height) {
    std::vector<std::uint32_t> region(static_cast<std::size_t>(chf.spanCount), kNone);
    std::vector<Region> regions(partition(chf, border, region));
    relate(chf, region, regions);
    std::vector<LayerGrid> out(assign_layers(regions, walkable_height * 4));
    const int w = chf.width - border * 2, h = chf.height - border * 2;
    const std::size_t cells = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    for (LayerGrid& l : out) {
        l.width = w;
        l.height = h;
        l.heights.assign(cells, 0xff);
        l.areas.assign(cells, 0);
        l.cons.assign(cells, 0);
        for (int a = 0; a < 3; ++a) {
            l.bmin[a] = chf.bmin[a];
            l.bmax[a] = chf.bmax[a];
        }
        const float edge = static_cast<float>(border) * chf.cs;
        l.bmin[0] += edge;
        l.bmin[2] += edge;
        l.bmax[0] -= edge;
        l.bmax[2] -= edge;
    }
    for (const Region& r : regions) {
        if (!r.base) continue;
        LayerGrid& l = out[r.layer];
        l.hmin = r.ymin;
        l.hmax = r.ymax;
        l.bmin[1] = chf.bmin[1] + static_cast<float>(l.hmin) * chf.ch;
        l.bmax[1] = chf.bmin[1] + static_cast<float>(l.hmax) * chf.ch;
    }
    const auto layer_of = [&](std::size_t span) { return region[span] != kNone ? regions[region[span]].layer : kNone; };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int cx = border + x, cy = border + y;
            const rcCompactCell& c = chf.cells[cx + cy * chf.width];
            for (std::uint32_t i = c.index, end = c.index + c.count; i < end; ++i) {
                const std::uint32_t mine = layer_of(i);
                if (mine == kNone) continue;
                const rcCompactSpan& s = chf.spans[i];
                LayerGrid& l = out[mine];
                const std::size_t at = static_cast<std::size_t>(x) + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                l.heights[at] = static_cast<unsigned char>(s.y - l.hmin);
                l.areas[at] = chf.areas[i];
                unsigned portal = 0, inside = 0;
                for (int dir = 0; dir < 4; ++dir) {
                    if (rcGetCon(s, dir) == RC_NOT_CONNECTED) continue;
                    const auto other = static_cast<std::size_t>(neighbour_span(chf, s, cx, cy, dir));
                    if (chf.areas[other] == RC_NULL_AREA) continue;
                    if (layer_of(other) != mine) {
                        // a portal: the height of both sides' higher one
                        portal |= 1u << dir;
                        const int lift = std::clamp(static_cast<int>(chf.spans[other].y) - l.hmin, 0, kHeightRange - 1);
                        l.heights[at] = std::max(l.heights[at], static_cast<unsigned char>(lift));
                    } else {
                        const int nx = x + rcGetDirOffsetX(dir), ny = y + rcGetDirOffsetY(dir);
                        if (nx >= 0 && ny >= 0 && nx < w && ny < h) inside |= 1u << dir;
                    }
                }
                l.cons[at] = static_cast<unsigned char>((portal << 4) | inside);
            }
        }
    return out;
}

std::uint32_t build_regions(const LayerGrid& g, int climb, std::vector<std::uint32_t>& region) {
    const auto w = static_cast<std::size_t>(g.width), h = static_cast<std::size_t>(g.height);
    struct Sweep {
        std::uint32_t samples = 0, id = 0, below = kNone;
    };
    std::vector<Sweep> sweeps;
    std::vector<std::uint32_t> touched;
    std::uint32_t count = 0;
    region.assign(w * h, kNone);
    for (std::size_t y = 0; y < h; ++y) {
        sweeps.clear();
        touched.assign(count, 0);
        for (std::size_t x = 0; x < w; ++x) {
            const std::size_t at = x + y * w;
            if (g.areas[at] == DT_TILECACHE_NULL_AREA) continue;
            std::uint32_t id = x > 0 && joined(g, at, at - 1, climb) ? region[at - 1] : kNone;
            if (id == kNone) {
                id = static_cast<std::uint32_t>(sweeps.size());
                sweeps.emplace_back();
            }
            if (y > 0 && joined(g, at, at - w, climb)) {
                const std::uint32_t below = region[at - w];
                Sweep& s = sweeps[id];
                if (s.samples == 0) s.below = below;
                if (s.below == below) {
                    ++s.samples;
                    ++touched[below];
                } else {
                    s.below = kNone;
                }
            }
            region[at] = id;
        }
        for (Sweep& s : sweeps) s.id = s.below != kNone && touched[s.below] == s.samples ? s.below : count++;
        for (std::size_t x = 0; x < w; ++x)
            if (std::uint32_t& r = region[x + y * w]; r != kNone) r = sweeps[r].id;
    }
    // neighbours in the order they are met, once for a run of meetings; a region joins its largest neighbour of one common border
    struct Monotone {
        std::uint32_t cells = 0, id = 0;
        std::uint8_t area = 0;
        std::vector<std::uint32_t> neighbours;
        void meet(std::uint32_t r) {
            if (neighbours.empty() || neighbours.back() != r) neighbours.push_back(r);
        }
    };
    std::vector<Monotone> runs(count);
    std::vector<std::vector<std::uint32_t>> members(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        runs[i].id = i;
        members[i].assign(1, i);
    }
    for (std::size_t at = 0; at < region.size(); ++at) {
        const std::uint32_t r = region[at];
        if (r == kNone) continue;
        ++runs[r].cells;
        runs[r].area = g.areas[at];
        if (at < w || !joined(g, at, at - w, climb) || region[at - w] == r) continue;
        runs[r].meet(region[at - w]);
        runs[region[at - w]].meet(r);
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t into = kNone, cells = 0;
        for (const std::uint32_t n : runs[i].neighbours) {
            const Monotone& o = runs[n];
            if (o.id == runs[i].id || o.area != runs[i].area || o.cells <= cells) continue;
            std::uint32_t borders = 0;
            for (const std::uint32_t m : members[runs[i].id])
                for (const std::uint32_t k : runs[m].neighbours) borders += runs[k].id == o.id ? 1u : 0u;
            if (borders != 1) continue;
            cells = o.cells;
            into = o.id;
        }
        if (into == kNone) continue;
        std::vector<std::uint32_t> moved = std::move(members[runs[i].id]);
        members[runs[i].id].clear();
        for (const std::uint32_t m : moved) runs[m].id = into;
        members[into].insert(members[into].end(), moved.begin(), moved.end());
    }
    std::vector<std::uint32_t> number(count, kNone);
    std::uint32_t left = 0;
    for (std::uint32_t i = 0; i < count; ++i)
        if (!members[i].empty()) number[i] = left++;
    for (std::uint32_t& r : region)
        if (r != kNone) r = number[runs[r].id];
    return left;
}

LayerGrid split_layer(LayerGrid& g, const std::vector<std::uint32_t>& region, std::uint32_t count) {
    LayerGrid rest = g;
    const std::vector<unsigned char> heights = g.heights;
    const auto second = [&](std::size_t at) { return region[at] >= count / 2; };
    const std::ptrdiff_t step[4] = {-1, g.width, 1, -static_cast<std::ptrdiff_t>(g.width)};
    for (std::size_t at = 0; at < region.size(); ++at) {
        if (region[at] == kNone) continue;
        LayerGrid& mine = second(at) ? rest : g;
        LayerGrid& other = second(at) ? g : rest;
        for (unsigned dir = 0; dir < 4; ++dir) {
            if (((mine.cons[at] >> dir) & 1u) == 0) continue;
            const auto next = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(at) + step[dir]);
            if (region[next] == kNone || second(next) == second(at)) continue;
            // a step into the other part: a portal, at the height of both sides' higher cell
            mine.cons[at] = static_cast<unsigned char>((mine.cons[at] & ~(1u << dir)) | (16u << dir));
            mine.heights[at] = std::max(mine.heights[at], heights[next]);
        }
        other.heights[at] = 0xff;
        other.areas[at] = DT_TILECACHE_NULL_AREA;
        other.cons[at] = 0;
    }
    return rest;
}

std::vector<LayerGrid> tile_layers(const rcCompactHeightfield& chf, const Voxels& vx) {
    std::vector<LayerGrid> layers = build_layers(chf, vx.border, vx.height);
    std::vector<std::uint32_t> region;
    for (std::size_t i = 0; i < layers.size(); ++i)
        for (std::uint32_t n = build_regions(layers[i], vx.climb, region); n > kMaxLayerRegions && layers.size() < kLayersPerStack; n = build_regions(layers[i], vx.climb, region))
            layers.push_back(split_layer(layers[i], region, n));
    return layers;
}

}  // namespace jage::navigation::detail
