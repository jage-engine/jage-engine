// The shore surf in the sampler: ground tiles, the shore field over them and the surf's lift (manual 37, "Shore surf").
#include "surf.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/physics/physics.hpp"

namespace jage::water {

namespace dm = core::detmath;

namespace {
constexpr double kCell = 0.5;             // m a cell, the renderer's at Medium and High
constexpr int kSide = 32;                 // cells a tile's side
constexpr double kTile = kCell * kSide;
constexpr double kFar = 4096;
constexpr double kBelow = 8;              // m under the level the ground is read to; deeper is this deep
constexpr double kWall = 1024;
constexpr double kSteepest = 0.8;
constexpr double kRange = 128;            // m offshore the sampler looks for a shore
constexpr int kSmooth = 4;                // cells the smoothing reaches
constexpr int kGround = kSide + 2;        // a ground tile holds a cell of each neighbour
constexpr int kField = kSide + 1;         // a field tile holds the next tile's first cells
constexpr int kRaw = kField + 2 * kSmooth;
constexpr int kRings = 10;                // rings of ground tiles past which nothing lies in reach
constexpr double kHalfRaw = 0.5 * kCell * kRaw * 1.4142135624;
constexpr std::size_t kKeptGround = 4096, kKeptFields = 1024;
constexpr double kTurn = 0.7853981634;    // an eighth of a turn
constexpr double kSwash = 0.9;
constexpr double kContact = 0.08;

double saturate(double v) { return std::clamp(v, 0.0, 1.0); }
double mix(double a, double b, double t) { return a + (b - a) * t; }
double smooth(double a, double b, double v) { const double t = saturate((v - a) / (b - a)); return t * t * (3.0 - 2.0 * t); }

struct Seed { double x = 0, z = 0; };     // in cells of the world's grid
using Key = std::pair<std::int64_t, std::int64_t>;

std::atomic<std::uint64_t> g_ground_built{0}, g_fields_built{0};
}  // namespace

// a tile's distance field: height over the level, m from the still-water line, the way up the beach
struct SurfTile {
    Key key;
    std::array<std::array<float, 4>, std::size_t{kField} * kField> cells;
    std::vector<float> exposure;  // a cell's share of the swell; empty where all of it arrives
};

namespace {
struct GroundTile {
    std::array<float, std::size_t{kGround} * kGround> height;  // over the level
    std::vector<Seed> seeds;
    bool shallow = false;                 // a cell a dry volume can wall off
    [[nodiscard]] double at(int i, int k) const { return static_cast<double>(height[static_cast<std::size_t>((k + 1) * kGround + i + 1)]); }
};

struct Frame { double level = 0, cap = 1, run = 0, drain = 0, range = 0; };
Frame frame_of(const SurfShape& s, float level) {
    Frame f;
    f.level = static_cast<double>(level);
    f.cap = std::max(2.0 * s.height, 1.0);
    f.run = std::min(1.5 * s.reach + 1.0, 60.0);
    f.drain = s.reach / f.cap;
    f.range = std::min(kRange, std::max(s.band + 3.0 * s.wavelength, f.run)) + kHalfRaw + 1.0;
    return f;
}

struct Fields {
    std::shared_ptr<const SurfTile> tile;  // null: no still-water line in reach
    int rings = 0;                         // the rings of ground tiles it was made from
    std::uint64_t used = 0;
};
struct Ground { std::shared_ptr<const GroundTile> tile; std::uint64_t used = 0; };
struct WalledBy { ecs::Entity entity; schema::Vec3 lo, hi; DryVolumes::Record record; const DryField* field; };

struct Body {
    std::mutex mutex;
    bool made = false;
    double height = 0, reach = 0, range = 0;
    float level = 0;
    std::uint64_t ground_seen = 0, epoch = 0, call = 0;
    std::shared_ptr<const DryVolumes> dry;
    std::shared_ptr<const detail::ExposureAsset> asked;    // the texture the body names, read or on its way
    std::shared_ptr<const std::atomic_bool> asked_ended;   // true once its read is over, with texels or refused
    std::uint64_t asked_version = 0;
    std::shared_ptr<const ExposureTexels> texels;          // what `wanted` was made from, with its rectangle
    double rect[4] = {};
    std::shared_ptr<const SurfExposure> wanted, exposure;  // the map that counts and the one the fields were made with
    std::map<Key, Ground> ground;
    std::map<Key, Fields> fields;
};
struct Bodies {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unordered_map<std::uint64_t, std::shared_ptr<Body>>> map;
    std::unordered_map<const ecs::World*, std::shared_ptr<const platform::ResolvedRoot>> projects;
};
// never destroyed: a World that outlives the statics of this file still releases its fields
Bodies& bodies() {
    static Bodies* b = new Bodies;
    return *b;
}

std::int64_t tile_of(double v) { return core::saturate_cast<std::int64_t>(std::floor(v / kTile)); }

std::shared_ptr<const GroundTile> make_ground(ecs::World& world, Key key, const Frame& f, const DryVolumes* dry) {
    auto t = std::make_shared<GroundTile>();
    const double x0 = static_cast<double>(key.first) * kTile - kCell, z0 = static_cast<double>(key.second) * kTile - kCell;
    physics::static_ground_heights(world, x0, z0, static_cast<float>(kCell), static_cast<std::uint32_t>(kGround), static_cast<float>(f.level - kBelow), static_cast<float>(f.level + f.cap + 3.0), t->height);
    for (int k = 0; k < kGround; ++k)
        for (int i = 0; i < kGround; ++i) {
            float& h = t->height[static_cast<std::size_t>(k * kGround + i)];
            const double over = std::isnan(h) ? -kBelow : static_cast<double>(h) - f.level;
            h = static_cast<float>(over);
            if (over < -0.5 || over > f.cap) continue;
            t->shallow = true;
            const schema::Vec3 at{static_cast<float>(x0 + (i + 0.5) * kCell), static_cast<float>(f.level), static_cast<float>(z0 + (k + 0.5) * kCell)};
            if (dry != nullptr && dry->contains(at)) h = static_cast<float>(kWall);
        }
    // the still-water line where a cell under the cap meets a water cell beside it with no steeper step
    constexpr int step[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (int k = 0; k < kSide; ++k)
        for (int i = 0; i < kSide; ++i) {
            const double here = t->at(i, k);
            if (here < 0 || here > f.cap) continue;
            double best = 2;
            Seed seed;
            for (const auto& d : step) {
                const double there = t->at(i + d[0], k + d[1]);
                if (there >= 0 || here - there > kSteepest * kCell) continue;
                const double u = here / (here - there);
                if (u >= best) continue;
                best = u;
                seed = {static_cast<double>(key.first * kSide + i) + 0.5 + d[0] * u, static_cast<double>(key.second * kSide + k) + 0.5 + d[1] * u};
            }
            if (best < 2) t->seeds.push_back(seed);
        }
    g_ground_built.fetch_add(1, std::memory_order_relaxed);
    return t;
}

// a field tile in the making: its rings of ground tiles and the nearest still-water point to its middle
struct Making {
    Key key;
    int rings = -1;
    double nearest = 1e30;
    bool done = false;
    std::vector<std::shared_ptr<const GroundTile>> around;  // (2 kRings + 1)^2, by tile offset
    std::shared_ptr<const SurfTile> tile;
    std::shared_ptr<const SurfExposure> exposure;
};
constexpr int kAcross = 2 * kRings + 1;
std::size_t slot(std::int64_t dx, std::int64_t dz) { return static_cast<std::size_t>((dz + kRings) * kAcross + dx + kRings); }

template <class Fn> void ring_tiles(int ring, Fn&& fn) {
    for (std::int64_t dz = -ring; dz <= ring; ++dz)
        for (std::int64_t dx = -ring; dx <= ring; dx += (dz == -ring || dz == ring) ? 1 : std::max(1, 2 * ring)) fn(dx, dz);
}

using Cell = std::array<double, 4>;

// the raw field of a cell of the world's grid: fsShoreField of water_shore.slang
Cell raw_cell(const Making& m, const Frame& f, std::int64_t ci, std::int64_t ck, std::span<const Seed> near) {
    const std::int64_t base_i = m.key.first * kSide, base_k = m.key.second * kSide;
    const auto height = [&](std::int64_t i, std::int64_t k) {
        const std::int64_t li = i - base_i, lk = k - base_k;
        const std::int64_t tx = li >= 0 ? li / kSide : -((kSide - 1 - li) / kSide), tz = lk >= 0 ? lk / kSide : -((kSide - 1 - lk) / kSide);
        if (std::max(std::abs(tx), std::abs(tz)) > m.rings) return -kBelow;
        const auto& t = m.around[slot(tx, tz)];
        return t ? t->at(static_cast<int>(li - tx * kSide), static_cast<int>(lk - tz * kSide)) : -kBelow;
    };
    const double here = height(ci, ck);
    const double x = static_cast<double>(ci) + 0.5, z = static_cast<double>(ck) + 0.5;
    double best = 1e30;
    Seed seed;
    for (const Seed& s : near) {
        const double d = (s.x - x) * (s.x - x) + (s.z - z) * (s.z - z);
        if (d < best) { best = d; seed = s; }
    }
    const Cell none{here, here < 0 ? -kFar : kFar, 0, 0};
    if (best > 1e29) return none;
    const double span = std::sqrt(best), run = span * kCell;
    const double dx = span > 1e-3 ? (seed.x - x) / span : 0, dz = span > 1e-3 ? (seed.z - z) / span : 0;
    if (here < 0) return run > kRange ? none : Cell{here, -run, dx, dz};
    if (here > f.cap || run > f.run) return {here, kFar, 0, 0};
    double last = here, highest = here, lowest = here, barrier = 0;
    std::int64_t pi = ci, pk = ck;
    const int steps = std::min(core::saturate_cast<int>(std::ceil(span)), 128);
    for (int n = 1; n <= steps; ++n) {
        const double along = std::min(static_cast<double>(n), span);
        const auto qi = core::saturate_cast<std::int64_t>(std::floor(x + dx * along)), qk = core::saturate_cast<std::int64_t>(std::floor(z + dz * along));
        const double h = height(qi, qk), climb = kSteepest * kCell;
        const double way = static_cast<double>((qi - pi) * (qi - pi) + (qk - pk) * (qk - pk));
        if (h > f.cap || (h - last) * (h - last) > climb * climb * way) return {here, kFar, 0, 0};
        if (h < 0) break;
        last = h;
        highest = std::max(highest, h);
        lowest = std::min(lowest, h);
        barrier = std::max(barrier, h - lowest);
        pi = qi;
        pk = qk;
    }
    const double drain = mix(0.25, 1.0, 1.0 - smooth(0.005, 0.04, barrier));
    return {here, std::max(run, highest * f.drain), -dx * drain, -dz * drain};
}

// fsShoreSmooth of water_shore.slang along one axis
Cell smooth_cell(const Cell* c, std::ptrdiff_t stride) {
    const Cell& here = *c;
    if (std::fabs(here[1]) > 0.5 * kFar) return here;
    static const std::array<double, kSmooth + 1> weights = [] {
        std::array<double, kSmooth + 1> w{};
        for (int k = 0; k <= kSmooth; ++k) w[static_cast<std::size_t>(k)] = dm::exp(-0.125 * k * k);
        return w;
    }();
    double sum = 0, sx = 0, sz = 0, total = 0;
    for (int k = -kSmooth; k <= kSmooth; ++k) {
        const Cell& v = c[k * stride];
        if (std::fabs(v[1]) > 0.5 * kFar) continue;
        const int far = std::abs(k);
        const double w = weights[static_cast<std::size_t>(far)] * (1.0 - smooth(0.0, 2.0 * kCell, std::fabs(v[1] - here[1]) - far * kCell));
        const double inv = 1.0 / std::sqrt(std::max(v[2] * v[2] + v[3] * v[3], 1e-8));
        sum += w * v[1];
        sx += w * v[2] * inv;
        sz += w * v[3] * inv;
        total += w;
    }
    const double len = std::sqrt(sx * sx + sz * sz), keep = std::sqrt(here[2] * here[2] + here[3] * here[3]);
    if (!(len * len > 1e-8)) return {here[0], sum / total, here[2], here[3]};
    return {here[0], sum / total, sx / len * keep, sz / len * keep};
}

void make_field(Making& m, const Frame& f) {
    std::vector<Seed> seeds;
    for (int ring = 0; ring <= m.rings; ++ring)
        ring_tiles(ring, [&](std::int64_t dx, std::int64_t dz) {
            const auto& t = m.around[slot(dx, dz)];
            if (t) seeds.insert(seeds.end(), t->seeds.begin(), t->seeds.end());
        });
    if (seeds.empty()) return;
    constexpr int kBlock = 8;
    const std::int64_t base_i = m.key.first * kSide - kSmooth, base_k = m.key.second * kSide - kSmooth;
    std::vector<Cell> raw(std::size_t{kRaw} * kRaw), across(std::size_t{kRaw} * kRaw);
    std::vector<Seed> near;
    bool any = false;
    for (int bk = 0; bk < kRaw; bk += kBlock)
        for (int bi = 0; bi < kRaw; bi += kBlock) {
            // the still-water points a cell of the block can be nearest to
            const double mx = static_cast<double>(base_i + bi) + 0.5 * kBlock, mz = static_cast<double>(base_k + bk) + 0.5 * kBlock;
            double best = 1e30;
            for (const Seed& s : seeds) best = std::min(best, (s.x - mx) * (s.x - mx) + (s.z - mz) * (s.z - mz));
            const double out = std::sqrt(best) + 1.4142135624 * kBlock + 1e-6;
            near.clear();
            for (const Seed& s : seeds) if ((s.x - mx) * (s.x - mx) + (s.z - mz) * (s.z - mz) <= out * out) near.push_back(s);
            for (int k = bk; k < std::min(bk + kBlock, kRaw); ++k)
                for (int i = bi; i < std::min(bi + kBlock, kRaw); ++i) {
                    Cell& c = raw[static_cast<std::size_t>(k * kRaw + i)];
                    c = raw_cell(m, f, base_i + i, base_k + k, near);
                    any = any || std::fabs(c[1]) < 0.5 * kFar;
                }
        }
    if (!any) return;
    for (int k = 0; k < kRaw; ++k)
        for (int i = kSmooth; i < kSmooth + kField; ++i) across[static_cast<std::size_t>(k * kRaw + i)] = smooth_cell(&raw[static_cast<std::size_t>(k * kRaw + i)], 1);
    auto out = std::make_shared<SurfTile>();
    out->key = m.key;
    for (int k = 0; k < kField; ++k)
        for (int i = 0; i < kField; ++i) {
            const Cell c = smooth_cell(&across[static_cast<std::size_t>((k + kSmooth) * kRaw + i + kSmooth)], kRaw);
            for (std::size_t n = 0; n < 4; ++n) out->cells[static_cast<std::size_t>(k * kField + i)][n] = static_cast<float>(c[n]);
        }
    if (m.exposure) {
        bool lee = false;
        out->exposure.resize(std::size_t{kField} * kField);
        for (int k = 0; k < kField; ++k)
            for (int i = 0; i < kField; ++i) {
                const double v = surf_exposure_at(*m.exposure, (static_cast<double>(m.key.first * kSide + i) + 0.5) * kCell, (static_cast<double>(m.key.second * kSide + k) + 0.5) * kCell);
                out->exposure[static_cast<std::size_t>(k * kField + i)] = static_cast<float>(v);
                lee = lee || v < 1.0;
            }
        if (!lee) out->exposure = {};
    }
    m.tile = std::move(out);
    g_fields_built.fetch_add(1, std::memory_order_relaxed);
}

template <class Fn> void each(const char* name, std::size_t count, std::size_t serial, Fn&& fn) {
    const auto run = [&fn](std::size_t b, std::size_t e) { for (std::size_t i = b; i < e; ++i) fn(i); };
    if (count > serial && jobs::started() && jobs::worker_count() > 1) {
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{name, "water", count, 1, run, &done, nullptr, false});
        jobs::wait(done);
    } else {
        run(0, count);
    }
}

// drops the ground tiles over a box and the fields made from them; `walls`: only those a dry volume can change
void drop_over(Body& b, double x0, double z0, double x1, double z1, bool walls) {
    std::vector<Key> gone;
    const auto over = [&](const Key& k) {
        const double lx = static_cast<double>(k.first) * kTile - kCell, lz = static_cast<double>(k.second) * kTile - kCell;
        return lx <= x1 && lx + kTile + 2 * kCell >= x0 && lz <= z1 && lz + kTile + 2 * kCell >= z0;
    };
    for (auto it = b.ground.begin(); it != b.ground.end();) {
        if (!over(it->first) || (walls && !it->second.tile->shallow)) { ++it; continue; }
        gone.push_back(it->first);
        it = b.ground.erase(it);
    }
    if (gone.empty()) return;
    ++b.epoch;
    std::erase_if(b.fields, [&](const auto& entry) {
        return std::any_of(gone.begin(), gone.end(), [&](const Key& k) { return std::max(std::abs(k.first - entry.first.first), std::abs(k.second - entry.first.second)) <= entry.second.rings; });
    });
}

std::vector<WalledBy> walls_of(const DryVolumes* dry, float level) {
    std::vector<WalledBy> out;
    if (dry == nullptr) return out;
    for (std::size_t i = 0; i < dry->volumes.size() && i < dry->records.size(); ++i) {
        const DryVolumes::Volume& v = dry->volumes[i];
        if (v.lo.y > level || v.hi.y < level) continue;
        const DryField* field = i < dry->field_of.size() && dry->field_of[i] < dry->fields.size() ? dry->fields[dry->field_of[i]].get() : nullptr;
        out.push_back({v.entity, v.lo, v.hi, dry->records[i], field});
    }
    return out;
}

// brings the kept tiles up to the ground, the body and the dry volumes of now
void refresh(ecs::World& world, Body& b, const SurfShape& shape, const Frame& frame, float level, const std::shared_ptr<const DryVolumes>& dry) {
    std::vector<physics::GroundBox> changed;
    const std::uint64_t now = physics::static_ground_changes(world, b.ground_seen, changed);
    // another map: the fields are made anew, the ground under them stays
    if (b.exposure != b.wanted) {
        b.fields.clear();
        ++b.epoch;
        b.exposure = b.wanted;
    }
    if (!b.made || b.height != shape.height || b.reach != shape.reach || b.level != level) {
        b.ground.clear();
        b.fields.clear();
        ++b.epoch;
        b.made = true;
        b.height = shape.height;
        b.reach = shape.reach;
        b.range = frame.range;
        b.level = level;
        b.dry = dry;
    } else {
        // the ground stays, but a field made with another range knows another stretch of still-water line
        if (b.range != frame.range) {
            b.fields.clear();
            ++b.epoch;
            b.range = frame.range;
        }
        const double lo = static_cast<double>(level) - kBelow, hi = static_cast<double>(level) + std::max(2.0 * shape.height, 1.0) + 3.0;
        for (const physics::GroundBox& c : changed)
            if (static_cast<double>(c.lo.y) <= hi && static_cast<double>(c.hi.y) >= lo) drop_over(b, static_cast<double>(c.lo.x), static_cast<double>(c.lo.z), static_cast<double>(c.hi.x), static_cast<double>(c.hi.z), false);
        if (b.dry != dry) {
            const std::vector<WalledBy> was = walls_of(b.dry.get(), level), is = walls_of(dry.get(), level);
            // a record's x and z are less the index's origin
            const bool moved = b.dry && dry && (b.dry->origin_x != dry->origin_x || b.dry->origin_z != dry->origin_z);
            std::unordered_map<std::uint64_t, const WalledBy*> before;
            for (const WalledBy& w : was) before[w.entity.id()] = &w;
            const auto drop = [&](const WalledBy& w) { drop_over(b, static_cast<double>(w.lo.x), static_cast<double>(w.lo.z), static_cast<double>(w.hi.x), static_cast<double>(w.hi.z), true); };
            for (const WalledBy& w : is) {
                const auto it = before.find(w.entity.id());
                if (it != before.end()) {
                    const WalledBy& o = *it->second;
                    const bool same = !moved && std::memcmp(o.record.m, w.record.m, sizeof w.record.m) == 0 && o.record.shape == w.record.shape && o.field == w.field;
                    before.erase(it);
                    if (same) continue;
                    drop(o);
                }
                drop(w);
            }
            for (const WalledBy& w : was) if (before.contains(w.entity.id())) drop(w);
            b.dry = dry;
        }
    }
    b.ground_seen = now;
}

std::uint32_t hash_of(std::uint32_t n) {
    n = (n ^ 61u) ^ (n >> 16u);
    n *= 9u;
    n = n ^ (n >> 4u);
    n *= 0x27d4eb2du;
    n = n ^ (n >> 15u);
    return n & 0xFFFFu;
}
double hash(std::uint32_t n) { return static_cast<double>(hash_of(n)) / 65535.0; }
double energy(std::uint32_t crest, double variation) { return 1.0 - variation * (0.36 - 0.36 * hash(crest + 91u)); }
double noise(double x, double z, std::uint32_t seed) {
    const double ix = std::floor(x), iz = std::floor(z);
    double fx = x - ix, fz = z - iz;
    fx = fx * fx * (3.0 - 2.0 * fx);
    fz = fz * fz * (3.0 - 2.0 * fz);
    const auto cell = [](double v) { return static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(std::clamp(v, -2e9, 2e9)) + 32768); };
    const std::uint32_t cx = cell(ix), cz = cell(iz), s = seed * 83492791u;
    const auto at = [&](std::uint32_t dx, std::uint32_t dz) { return hash(((cx + dx) * 73856093u) ^ ((cz + dz) * 19349663u) ^ s); };
    return mix(mix(at(0, 0), at(1, 0), fx), mix(at(0, 1), at(1, 1), fx), fz);
}

struct Cycles { std::uint32_t whole = 0; double fraction = 0; };
Cycles cycles_at(const SurfShape& p, double seconds) {
    // the shader's rate is the quotient of two floats
    const float rate = static_cast<float>(p.speed) / static_cast<float>(p.wavelength);
    const double n = std::max(0.0, seconds) * static_cast<double>(rate), whole = std::floor(n);
    return {core::saturate_cast<std::uint32_t>(dm::fmod(whole, 4294967296.0)), n - whole};
}
double alongshore(double x, double z, const Cycles& c, double variation) {
    const double along = 0.25 * dm::sin(x * 0.0181 + z * 0.0102) + 0.12 * dm::sin(z * 0.0322 - x * 0.0143 + 1.3);
    if (variation <= 0) return along;
    const double turn = (static_cast<double>(c.whole & 7u) + c.fraction) * kTurn;
    return along + variation * (0.119 * dm::sin(x * 0.231 + z * 0.078 + turn) + 0.052 * dm::sin(z * 0.197 - x * 0.419 - 2.0 * turn));
}
double set_phase(const Cycles& c, double along, double travel, double variation) {
    const double t = c.fraction + along + travel;
    if (variation <= 0) return t;
    const double a = (static_cast<double>(c.whole & 7u) + t) * kTurn, b = 3.0 * a + 0.6;
    return t + variation * (0.21 * dm::sin(a) + 0.09 * dm::sin(b));
}
double travel_to(const SurfShape& p, double s) {
    if (s >= p.band) return (s + p.band) / p.wavelength;
    const double start = std::clamp(kSwash * p.wavelength / std::max(3.0 * p.reach, 0.001), 0.75, 3.0);
    const double u = s / p.band, b = 5.0 - 2.0 * start, c = start - 3.0;
    return (s * (start + u * (b + u * c)) - 0.075 * p.wavelength * (1.0 - u) * (1.0 - u) * (1.0 + 2.0 * u)) / p.wavelength;
}

// surf_water's height
double water_height(const SurfShape& p, double s, const Cycles& c, double along) {
    s = std::max(s, 0.0);
    const double phase = set_phase(c, along, travel_to(p, s), p.variation), k0 = std::floor(phase), u = phase - k0;
    const std::uint32_t wave = c.whole + static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(k0));
    const double w = mix(kContact, 0.45, saturate(s / (2.0 * p.band)));
    const double front = saturate((u - (1.0 - w)) / w), back = saturate(u / (1.0 - w));
    const double profile = u >= 1.0 - w ? front * front * (3.0 - 2.0 * front) : 1.0 - back * back * (3.0 - 2.0 * back);
    double amplitude = p.height * (1.0 - smooth(p.band + p.wavelength, p.band + 3.0 * p.wavelength, s)) * (s >= p.band ? std::sqrt(std::sqrt(p.band / s)) : 0.4 + 0.6 * std::sqrt(s / p.band));
    if (p.variation > 0) amplitude *= mix(energy(wave, p.variation), energy(wave + 1u, p.variation), smooth(0.3, 0.64, u)) * (1.0 - p.variation * (0.12 - 0.12 * dm::sin(18.0 * along)));
    return amplitude * (profile - 0.35);
}

// surf_shore's sheet and depth
struct Sheet { double sheet = 0, depth = 0; };
Sheet shore_sheet(const SurfShape& p, double d, double rise, double drain, double x, double z, const Cycles& c, double along, double exposure) {
    Sheet o;
    const double period = p.wavelength / p.speed;
    const double t = set_phase(c, along, 0.0, p.variation) + 0.5 * kContact * p.variation, k0 = std::floor(t), a = t - k0;
    const std::uint32_t n = c.whole + static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(k0));
    const double edge = std::max(0.03, 0.75 * kCell), soft = 0.1 + 0.015 * p.reach, patch = noise(x * 0.45, z * 0.45, 5u);
    o.sheet = o.depth = 1.0 - smooth(-soft, soft, d);
    const double travel = d > 0 ? std::max(d, rise * (p.reach / std::max(2.0 * p.height, 1.0))) : d;
    const double dw = travel + mix(0.2 * patch * saturate(travel), 0.65 * (patch - 0.5) * saturate(0.5 * travel), p.channels);
    const double soak = std::min(0.14, 0.6 / (period * kSwash)), thick = 1.3 - 0.8 * patch;
    for (std::uint32_t k = 0; k < 3; ++k) {
        const std::uint32_t m = n - k;
        double span = kSwash, peak = 0.5;
        if (p.channels > 0) {
            const double channel = noise(x * 0.19, z * 0.19, m + 137u);
            span += p.channels * (channel - 0.5) * 0.18;
            peak = mix(0.5, mix(0.32, 0.46, channel), p.channels);
        }
        const double age = (a + static_cast<double>(k)) / span, s = age < peak ? 0.5 * age / peak : 0.5 + 0.5 * (age - peak) / (1.0 - peak);
        if (s >= 1.0) continue;
        double run = p.reach * (0.5 + 0.5 * noise(x / 20.0 + hash(m * 2u + 1u) * 64.0, z / 20.0 + hash(m * 2u + 2u) * 64.0, m)) * std::sqrt(energy(m, p.variation));
        if (exposure < 1.0) run *= exposure;
        const double lower = run / 3.0, band = std::max(edge, 0.035 * run);
        const double up = std::min(s, 0.5), ebb = saturate((s - 0.6) / 0.4);
        const double over = run * 4.0 * up * (1.0 - up) - dw, returning = lower - lower * ebb * ebb - dw;
        const double absorb = smooth(0.5, 0.5 + soak, s);
        const double feather = edge + p.channels * mix(0.06, 0.42, smooth(0.46, 0.95, s)) * thick;
        const double incoming = smooth(-feather, feather, over) * (1.0 - absorb), outgoing = smooth(-band, band, returning) * drain * absorb;
        o.sheet = std::max(o.sheet, incoming + outgoing);
        o.depth = std::max(o.depth, incoming * saturate(over / std::max(0.3 * run, 0.1)) + outgoing * saturate(returning / std::max(0.3 * lower, 0.1)));
    }
    return o;
}

struct Place { bool in = false; double height = 0, distance = 0, inside = 0, drain = 0, exposure = 1; };
// shore_field_at
Place place_at(const SurfTile& t, double x, double z) {
    Place o;
    const double qx = std::clamp(x / kCell - 0.5 - static_cast<double>(t.key.first * kSide), 0.0, static_cast<double>(kSide)), qz = std::clamp(z / kCell - 0.5 - static_cast<double>(t.key.second * kSide), 0.0, static_cast<double>(kSide));
    const int i = std::min(core::saturate_cast<int>(qx), kSide - 1), k = std::min(core::saturate_cast<int>(qz), kSide - 1);
    const double tx = qx - i, tz = qz - k;
    const double w[4] = {(1 - tx) * (1 - tz), tx * (1 - tz), (1 - tx) * tz, tx * tz};
    double held = 0, vx = 0, vz = 0;
    if (!t.exposure.empty()) {
        o.exposure = 0;
        for (int n = 0; n < 4; ++n) o.exposure += w[n] * static_cast<double>(t.exposure[static_cast<std::size_t>((k + n / 2) * kField + i + n % 2)]);
    }
    for (int n = 0; n < 4; ++n) {
        const auto& c = t.cells[static_cast<std::size_t>((k + n / 2) * kField + i + n % 2)];
        const double y = static_cast<double>(c[1]), dx = static_cast<double>(c[2]), dz = static_cast<double>(c[3]);
        if (std::fabs(y) >= 0.5 * kFar || (y < 0 && dx * dx + dz * dz < 1e-4)) continue;
        held += w[n];
        o.height += w[n] * static_cast<double>(c[0]);
        o.distance += w[n] * y;
        vx += w[n] * dx;
        vz += w[n] * dz;
    }
    if (held < 1e-3) return o;
    o.in = true;
    o.height /= held;
    o.distance /= held;
    o.inside = smooth(0.5, 0.9, held);
    o.drain = smooth(0.3, 0.96, std::sqrt(vx * vx + vz * vz) / held);
    return o;
}

// surf_lift of shore_profile.slang without the camera's distance
double lift_of(const SurfShape& whole, const Place& f, double seconds, double scene_x, double scene_z) {
    if (!f.in || f.inside <= 0 || -f.distance >= whole.band + 3.0 * whole.wavelength || f.distance > whole.reach) return 0;
    // in a lee the wave is lower and runs up less far; where it arrives when stays, so no crest tears along the lee's edge
    SurfShape lee;
    if (f.exposure < 1.0) {
        if (f.exposure <= 0) return 0;
        lee = whole;
        lee.height *= f.exposure;
    }
    const SurfShape& p = f.exposure < 1.0 ? lee : whole;
    const double x = p.phase[0] * scene_x + p.phase[1] * scene_z + p.place[0], z = p.phase[2] * scene_x + p.phase[3] * scene_z + p.place[1];
    const Cycles c = cycles_at(p, seconds);
    const double along = alongshore(x, z, c, p.variation);
    double lift = water_height(p, -f.distance, c, along);
    const double width = std::min(mix(1.5, 1.0, p.channels), 0.25 * p.band), from = -mix(1.0, 0.3, p.channels) * width;
    if (f.distance > from) {
        double run = 0;
        if (p.reach > 0 && f.height < p.height) {
            const Sheet sheet = shore_sheet(whole, f.distance, f.height, f.drain, x, z, c, along, f.exposure);
            const double bore = p.channels * std::max(0.0, lift) * sheet.sheet * (1.0 - smooth(0.0, width, f.distance));
            run = (std::max(0.0, f.height) * sheet.sheet + std::max(bore, mix(0.12, 0.17, p.channels) * p.height * sheet.depth)) * (1.0 - smooth(0.65 * p.height, p.height, f.height));
        }
        lift = mix(lift, run, smooth(from, 0.15 * p.channels * width, f.distance));
    }
    return f.inside * (1.0 - smooth(0.75 * kRange, kRange, -f.distance)) * lift;
}

template <class T> SurfShape shape_of(const T& b) noexcept {
    const auto bound = [](float v, float lo, float hi, float d) { return static_cast<double>(std::isfinite(v) ? std::clamp(v, lo, hi) : d); };
    const auto share = [](float v) { return static_cast<double>(std::floor((std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 1.0f) * 63.0f + 0.5f)) / 63.0; };
    SurfShape s;
    s.height = bound(b.surf_height, 0.0f, 10.0f, 0.0f);
    s.wavelength = bound(b.surf_wavelength, 2.0f, 500.0f, 24.0f);
    s.speed = bound(b.surf_speed, 0.5f, 40.0f, 6.0f);
    s.band = bound(b.surf_band, 0.5f, 500.0f, 16.0f);
    s.reach = bound(b.surf_reach, 0.0f, 200.0f, 8.0f);
    s.variation = share(b.surf_variation);
    s.channels = share(b.surf_channels);
    s.exposure = exposure_ref(b);
    return s;
}
}  // namespace

SurfShape surf_shape(const Ocean& ocean) noexcept { return shape_of(ocean); }
SurfShape surf_shape(const Water& water) noexcept { return shape_of(water); }

namespace {
SurfShape placed(SurfShape s, const OceanBinding& frame, double height) noexcept {
    const auto& m = frame.phase_rotation.m;
    s.phase[0] = m[0]; s.phase[1] = m[2]; s.phase[2] = m[6]; s.phase[3] = m[8];
    const core::Vec3d at = surface_phase_position(frame, {frame.scene_zero.x, height, frame.scene_zero.z});
    s.place[0] = at.x; s.place[1] = at.z;
    return s;
}
}  // namespace
SurfShape surf_shape(const Ocean& ocean, const OceanBinding& frame) noexcept { return placed(shape_of(ocean), frame, 0); }
SurfShape surf_shape(const Water& water, const OceanBinding& frame, float level) noexcept { return placed(shape_of(water), frame, static_cast<double>(level)); }

namespace {
std::shared_ptr<Body> body_of(ecs::World& world, ecs::Entity entity) {
    Bodies& all = bodies();
    const std::lock_guard<std::mutex> lock(all.mutex);
    auto& own = all.map[&world];
    if (!own.contains(entity.id())) std::erase_if(own, [&](const auto& kv) { return !world.alive(ecs::Entity::from_id(kv.first)); });
    std::shared_ptr<Body>& b = own[entity.id()];
    if (!b) b = std::make_shared<Body>();
    return b;
}

std::shared_ptr<const platform::ResolvedRoot> project_of(const ecs::World& world) {
    if (auto root = scene::project_root_of(world)) return root;
    Bodies& all = bodies();
    const std::lock_guard<std::mutex> lock(all.mutex);
    const auto it = all.projects.find(&world);
    return it == all.projects.end() ? nullptr : it->second;
}

// the map the body names becomes the wanted one once its texture is read, until then the one before it stays; the body's lock is held
void follow_exposure(const ecs::World& world, Body& b, const ExposureRef& ref) {
    if (ref.asset == 0) {
        b.asked.reset();
        b.texels.reset();
        b.wanted.reset();
        return;
    }
    if (const std::uint64_t version = detail::exposure_version(); !b.asked || b.asked->id() != ref.asset || b.asked_version != version) {
        std::shared_ptr<std::atomic_bool> ended;
        b.asked = detail::exposure_asset(project_of(world), ref.asset, false, &ended);
        b.asked_ended = std::move(ended);
        b.asked_version = version;
    }
    // asked before the texels: a read that ends in between counts from the next call on
    const bool over = !b.asked || (b.asked_ended && b.asked_ended->load(std::memory_order_acquire));
    const std::shared_ptr<const ExposureTexels> texels = b.asked ? b.asked->read() : nullptr;
    if (!texels) {
        // refused, or no project to read it from: the whole surf; on its way: what counted before
        if (over) { b.texels.reset(); b.wanted.reset(); }
        return;
    }
    const double rect[4] = {static_cast<double>(ref.min.x), static_cast<double>(ref.min.y), static_cast<double>(ref.max.x), static_cast<double>(ref.max.y)};
    if (b.texels == texels && std::equal(std::begin(rect), std::end(rect), std::begin(b.rect))) return;
    b.texels = texels;
    std::copy(std::begin(rect), std::end(rect), std::begin(b.rect));
    // neither a rectangle without area nor one whose texels are finer than the field can show
    const double wide = rect[2] - rect[0], deep = rect[3] - rect[1];
    if (!std::isfinite(wide) || !std::isfinite(deep) || wide < kExposureFinest * static_cast<double>(texels->width) || deep < kExposureFinest * static_cast<double>(texels->height)) {
        core::emit(core::Severity::Error, "water", "surf_exposure_min and surf_exposure_max span " + std::to_string(wide) + " x " + std::to_string(deep) + " m for " + std::to_string(texels->width) + " x " +
                   std::to_string(texels->height) + " texels of 0.125 m at least: the body keeps its whole surf (manual 37, \"Quiet water behind an island\")");
        b.wanted.reset();
        return;
    }
    b.wanted = std::make_shared<const SurfExposure>(SurfExposure{rect[0], rect[1], rect[2], rect[3], texels});
}
}  // namespace

std::shared_ptr<const SurfExposure> surf_exposure(ecs::World& world, ecs::Entity entity, const ExposureRef& ref) {
    const std::shared_ptr<Body> body = body_of(world, entity);
    const std::lock_guard<std::mutex> lock(body->mutex);
    follow_exposure(world, *body, ref);
    return body->wanted;
}

void detail::set_surf_project(const ecs::World& world, std::shared_ptr<const platform::ResolvedRoot> root) {
    Bodies& all = bodies();
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.projects[&world] = std::move(root);
}

void detail::adopt_exposure(ecs::World& world, ecs::Entity entity, std::shared_ptr<const ExposureAsset> asset, std::shared_ptr<const std::atomic_bool> ended) {
    const std::shared_ptr<Body> body = body_of(world, entity);
    const std::lock_guard<std::mutex> lock(body->mutex);
    body->asked = std::move(asset);
    body->asked_ended = std::move(ended);
    body->asked_version = exposure_version();
}

SurfBuilds surf_builds() noexcept { return {g_ground_built.load(), g_fields_built.load()}; }

double surf_seconds(const ecs::World& world, double seconds) {
    double set = 0;
    return surface_time(world, set) ? set : seconds;
}

SurfTiles surf_tiles(ecs::World& world, ecs::Entity entity, const SurfShape& shape, float level, const std::shared_ptr<const DryVolumes>& dry, std::span<const double> x, std::span<const double> z) {
    SurfTiles out;
    out.of.resize(x.size());
    if (x.empty() || !shape.present() || !std::isfinite(level) || !physics::has_static_ground(world)) return out;
    const std::shared_ptr<Body> body = body_of(world, entity);
    const Frame frame = frame_of(shape, level);
    std::map<Key, std::size_t> wanted;
    std::vector<Making> making;
    std::vector<std::size_t> from(x.size(), SIZE_MAX);
    std::uint64_t epoch = 0;
    std::shared_ptr<const SurfExposure> exposure;
    {
        const std::lock_guard<std::mutex> lock(body->mutex);
        follow_exposure(world, *body, shape.exposure);
        refresh(world, *body, shape, frame, level, dry);
        epoch = body->epoch;
        exposure = body->exposure;
        ++body->call;
        for (std::size_t i = 0; i < x.size(); ++i) {
            if (!std::isfinite(x[i]) || !std::isfinite(z[i]) || std::fabs(x[i]) > 1e8 || std::fabs(z[i]) > 1e8) continue;
            // the tile whose cells hold the four around the point
            const Key key{tile_of(x[i] - 0.5 * kCell), tile_of(z[i] - 0.5 * kCell)};
            if (const auto it = body->fields.find(key); it != body->fields.end()) {
                it->second.used = body->call;
                out.of[i] = it->second.tile;
                continue;
            }
            const auto [it, fresh] = wanted.try_emplace(key, making.size());
            if (fresh) {
                making.push_back({});
                making.back().key = key;
                making.back().around.resize(std::size_t{kAcross} * kAcross);
                making.back().exposure = exposure;
            }
            from[i] = it->second;
        }
    }
    if (making.empty()) return out;
    JAGE_PROFILE_ZONE("water.surf.field", "water");
    // the ground in rings around each field tile, until no nearer still-water point can follow
    std::map<Key, std::shared_ptr<const GroundTile>> ground;
    for (int ring = 0; ring <= kRings; ++ring) {
        std::vector<Key> missing;
        {
            const std::lock_guard<std::mutex> lock(body->mutex);
            for (Making& m : making) {
                const double nearest = (ring - 0.5) * kTile;
                m.done = m.done || (ring > 1 && nearest > std::min(m.nearest + 2.0 * kHalfRaw + 1.0, frame.range));
                if (m.done) continue;
                ring_tiles(ring, [&](std::int64_t dx, std::int64_t dz) {
                    const Key key{m.key.first + dx, m.key.second + dz};
                    const auto [it, fresh] = ground.try_emplace(key);
                    if (!fresh) return;
                    if (const auto kept = body->ground.find(key); body->epoch == epoch && kept != body->ground.end()) {
                        kept->second.used = body->call;
                        it->second = kept->second.tile;
                    } else {
                        missing.push_back(key);
                    }
                });
            }
        }
        std::vector<std::shared_ptr<const GroundTile>> made(missing.size());
        each("water.surf.ground", missing.size(), 3, [&](std::size_t i) { made[i] = make_ground(world, missing[i], frame, dry.get()); });
        for (std::size_t i = 0; i < missing.size(); ++i) ground[missing[i]] = made[i];
        bool open = false;
        for (Making& m : making) {
            if (m.done) continue;
            open = true;
            m.rings = ring;
            const double mx = (static_cast<double>(m.key.first) + 0.5) * kSide, mz = (static_cast<double>(m.key.second) + 0.5) * kSide;
            ring_tiles(ring, [&](std::int64_t dx, std::int64_t dz) {
                const auto& t = ground[{m.key.first + dx, m.key.second + dz}];
                m.around[slot(dx, dz)] = t;
                for (const Seed& s : t->seeds) m.nearest = std::min(m.nearest, kCell * std::sqrt((s.x - mx) * (s.x - mx) + (s.z - mz) * (s.z - mz)));
            });
        }
        if (!open) break;
    }
    each("water.surf.fields", making.size(), 1, [&](std::size_t i) { make_field(making[i], frame); });
    for (std::size_t i = 0; i < x.size(); ++i) if (from[i] != SIZE_MAX) out.of[i] = making[from[i]].tile;
    const std::lock_guard<std::mutex> lock(body->mutex);
    if (body->epoch != epoch) return out;
    for (auto& [key, tile] : ground) body->ground[key] = {tile, body->call};
    for (Making& m : making) body->fields[m.key] = {m.tile, m.rings, body->call};
    if (body->fields.size() > kKeptFields) std::erase_if(body->fields, [&](const auto& e) { return e.second.used != body->call; });
    if (body->ground.size() > kKeptGround) std::erase_if(body->ground, [&](const auto& e) { return e.second.used != body->call; });
    return out;
}

SurfLift surf_lift(const SurfTile* tile, const SurfShape& shape, double seconds, double x, double z, bool slopes) {
    SurfLift o;
    if (tile == nullptr || !shape.present()) return o;
    const Place at = place_at(*tile, x, z);
    if (!at.in) return o;
    constexpr double kMetres = 0.05, kSeconds = 1.0 / 256.0;
    o.height = lift_of(shape, at, seconds, x, z);
    o.rate = (lift_of(shape, at, seconds + kSeconds, x, z) - o.height) / kSeconds;
    if (!slopes) return o;
    // towards the tile's middle, so both points lie in it
    const double dx = x / kTile - static_cast<double>(tile->key.first) < 0.5 ? kMetres : -kMetres, dz = z / kTile - static_cast<double>(tile->key.second) < 0.5 ? kMetres : -kMetres;
    o.slope_x = (lift_of(shape, place_at(*tile, x + dx, z), seconds, x + dx, z) - o.height) / dx;
    o.slope_z = (lift_of(shape, place_at(*tile, x, z + dz), seconds, x, z + dz) - o.height) / dz;
    return o;
}

void release_surf(ecs::World& world) {
    Bodies& all = bodies();
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.map.erase(&world);
    all.projects.erase(&world);
}

}  // namespace jage::water
