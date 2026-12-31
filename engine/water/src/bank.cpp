#include "jage/water/bank.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>
#include <numbers>
#include <set>
#include <tuple>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/scene/paint_pattern.hpp"

namespace jage::water {
namespace {
using scene::paint::mix;
using scene::paint::share_of;
using scene::paint::Place;
using scene::paint::Pattern;
namespace dm = core::detmath;

double cross(Vec3 a, Vec3 b, double x, double z) {
    return (double(b.x) - double(a.x)) * (z - double(a.z)) - (double(b.z) - double(a.z)) * (x - double(a.x));
}
double reach(const BankBand& b) { return double(std::max(std::abs(b.from), std::abs(b.to)) + b.fade); }
double smooth(double t) { t = std::clamp(t, 0.0, 1.0); return t * t * (3 - 2 * t); }
double noise(std::uint64_t seed, double x, double z) {
    x /= 6; z /= 6;
    const auto i = core::saturate_cast<std::int64_t>(std::floor(x)), j = core::saturate_cast<std::int64_t>(std::floor(z));
    const auto at = [&](std::int64_t a, std::int64_t b) { return share_of(mix(mix(seed, static_cast<std::uint64_t>(a)), static_cast<std::uint64_t>(b))); };
    const double u = smooth(x - double(i)), v = smooth(z - double(j));
    return (at(i, j) * (1 - u) + at(i + 1, j) * u) * (1 - v) + (at(i, j + 1) * (1 - u) + at(i + 1, j + 1) * u) * v;
}
struct Near {
    double distance = 1e30, height = 0, yaw = 0;
    Bend bend = Bend::Any;
};
Near closest(const BankTile& tile, double x, double z) {
    Near n;
    double best = 1e60;
    for (const BankEdge& edge : tile.edges) {
        const auto [a, b, side, bend] = edge;
        const double dx = double(b.x) - double(a.x), dz = double(b.z) - double(a.z);
        const double px = x - double(a.x), pz = z - double(a.z);
        const double t = (px * dx + pz * dz) / (dx * dx + dz * dz);
        const double f = std::clamp(t, 0.0, 1.0);
        const double u = px - dx * f, v = pz - dz * f, d = u * u + v * v;
        if (d >= best) continue;
        best = d;
        n.distance = std::sqrt(d) * (cross(a, b, x, z) * double(side) < 0 ? -1 : 1);
        n.height = double(a.y) + (double(b.y) - double(a.y)) * f;
        n.yaw = dm::atan2(-dz, dx);
        n.bend = bend;
    }
    return n;
}
schema::Quat rotation(Vec3 normal, double yaw) {
    const double flat = std::sqrt(2 * (1 + double(normal.y)));
    const double x = double(normal.z) / flat, z = -double(normal.x) / flat, w = flat * 0.5;
    double s = 0, c = 0;
    dm::sincos(yaw * 0.5, s, c);
    return {float(x*c - z*s), float(w*s), float(z*c + x*s), float(w*c)};
}
template<class T> void put(std::vector<std::uint8_t>& out, std::span<const T> rows) {
    if (rows.empty()) return;
    const auto* p = reinterpret_cast<const std::uint8_t*>(rows.data());
    out.insert(out.end(), p, p + rows.size_bytes());
}
}  // namespace

std::vector<BankEdge> bank_edges(const scene::Mat4& world, Vec3 lake, const spline::SweepMesh* river) {
    std::vector<BankEdge> edges;
    const auto add = [&](Vec3 a, Vec3 b, Vec3 wet, double turn) {
        if (a.x == b.x && a.z == b.z) return;
        const float side = cross(a, b, double(wet.x), double(wet.z)) > 0 ? -1.0f : 1.0f;
        const double angle = turn * double(side);
        edges.push_back({a, b, side, std::abs(angle) < 1e-5 ? Bend::Any : angle > 0 ? Bend::Inner : Bend::Outer});
    };
    if (!river) {
        const float x = lake.x / 2, y = lake.y / 2, z = lake.z / 2;
        const Vec3 ring[] = {{-x,y,-z}, {x,y,-z}, {x,y,z}, {-x,y,z}};
        for (int i = 0; i < 4; ++i) add(world.transform_point(ring[i]), world.transform_point(ring[(i+1)%4]), world.transform_point({0,y,0}), 0);
    } else if (river->ring_stride >= 2 && river->positions.size() / river->ring_stride >= river->ring_count) {
        const auto point = [&](std::size_t i, bool right) { return world.transform_point(river->positions[i * river->ring_stride + (right ? river->ring_stride - 1 : 0)]); };
        const auto mid = [&](std::size_t i) { const auto a = point(i, false), b = point(i, true); return Vec3{(a.x+b.x)/2, (a.y+b.y)/2, (a.z+b.z)/2}; };
        for (std::size_t i = 1; i < river->ring_count; ++i) {
            const auto a = mid(i-1), b = mid(i);
            double turn = 0;
            if (i > 1) { const Vec3 p = mid(i-2); turn += cross(a, b, double(p.x), double(p.z)); }
            if (i+1 < river->ring_count) { const Vec3 p = mid(i+1); turn += cross(a, b, double(p.x), double(p.z)); }
            for (bool right : {false, true}) add(point(i-1, right), point(i, right), a, turn);
        }
    }
    return edges;
}

BankPlan plan_bank(const BankRule& rule, std::uint64_t body, std::uint32_t seed, std::span<const BankEdge> edges,
                   const BankEdits& edits, const scene::WorldGrid* grid) {
    JAGE_PROFILE_ZONE("water.bank.plan", "water");
    BankPlan plan;
    const double size = grid ? grid->cell : 64, ox = grid ? grid->origin_x : 0, oz = grid ? grid->origin_z : 0;
    if (!(size >= 1)) return plan;
    const auto cell = [&](double x, double z) {
        const auto index = [&](double v) { return static_cast<std::int32_t>(std::clamp(std::floor(v / size), -1e8, 1e8)); };
        return BankCell{index(x-ox), index(z-oz)};
    };
    const auto tile = [&](BankCell c) -> BankTile& {
        auto [it, fresh] = plan.try_emplace(c);
        auto& t = it->second;
        if (fresh) {
            t.x = ox + double(c.x) * size; t.z = oz + double(c.z) * size; t.size = size;
            t.seed = mix(mix(body, seed), mix(static_cast<std::uint32_t>(c.x), static_cast<std::uint32_t>(c.z)));
            t.source = mix(mix(t.seed, mix(rule.hash,grid ? 1u : 0u)), mix(std::bit_cast<std::uint64_t>(t.x), std::bit_cast<std::uint64_t>(t.z)));
        }
        return t;
    };
    double width = 0;
    for (const auto& b : rule.bands) width = std::max(width, reach(b));
    for (const auto& e : edges) {
        const Vec3 a = e.a, b = e.b;
        if (!std::isfinite(a.x+a.y+a.z+b.x+b.y+b.z) || (a.x == b.x && a.z == b.z)) continue;
        const BankCell lo = cell(double(std::min(a.x,b.x))-width, double(std::min(a.z,b.z))-width);
        const BankCell hi = cell(double(std::max(a.x,b.x))+width, double(std::max(a.z,b.z))+width);
        if (std::int64_t(hi.x-lo.x+1) * (hi.z-lo.z+1) > 65536) return {};
        for (auto z = lo.z; z <= hi.z; ++z) for (auto x = lo.x; x <= hi.x; ++x) {
            BankTile& t = tile({x,z});
            t.edges.push_back(e);
        }
    }
    static_assert(sizeof(BankEdge) == 32);
    const auto order = [](const BankEdge& e) { return std::tie(e.a.x,e.a.y,e.a.z,e.b.x,e.b.y,e.b.z,e.outside,e.bend); };
    for (auto& pair : plan) {
        auto& t = pair.second;
        std::sort(t.edges.begin(),t.edges.end(),[&](const auto& a, const auto& b) { return order(a) < order(b); });
        t.source = core::xxh64(t.edges.data(),t.edges.size()*sizeof(BankEdge),mix(t.source,std::bit_cast<std::uint64_t>(size)));
    }
    for (const auto& [id, e] : edits) {
        if (!e.removed) {
            auto& t = tile(cell(double(e.piece.position.x), double(e.piece.position.z)));
            t.kept.push_back(e.piece);
            if (!e.prefab.empty()) {
                t.kept.back().band = 64;
                t.source = mix(t.source,core::fnv1a64(e.prefab));
            }
            t.source = core::xxh64(&e.piece, sizeof e.piece, t.source);
        }
        for (auto& [key, t] : plan) if ((id >> 40) == (t.seed >> 40)) t.source = mix(t.source, id);
    }
    return plan;
}

BankChunk lay_bank(const BankRule& rule, const BankTile& tile, const BankEdits& edits, const BankSample& ground, std::uint32_t quads) {
    JAGE_PROFILE_ZONE("water.bank.chunk", "water");
    BankChunk chunk{tile.source, tile.kept, {}};
    std::map<std::pair<int,int>, std::vector<std::size_t>> occupied;
    const auto count = [&](const BankPiece& p, std::size_t index) {
        occupied[{core::saturate_cast<int>(std::floor(p.position.x)), core::saturate_cast<int>(std::floor(p.position.z))}].push_back(index);
    };
    for (std::size_t i = 0; i < chunk.pieces.size(); ++i) count(chunk.pieces[i], i);
    for (std::uint32_t k = 0; k < rule.bands.size(); ++k) {
        const BankBand& b = rule.bands[k];
        if (b.density <= 0) continue;
        const bool mask = b.prefabs.empty();
        if (mask && !quads) continue;
        const auto seed = mix(tile.seed, mix(k, b.seed));
        Pattern pattern(static_cast<std::uint32_t>(seed), scene::paint::Kind::Rock, b.spacing);
        std::set<std::uint64_t> seen;
        const auto place = [&](const Place& p, std::uint32_t i, std::uint32_t j) {
            if (p.x >= tile.x + tile.size || p.z >= tile.z + tile.size || !seen.insert(p.key).second) return;
            const auto n = closest(tile, p.x, p.z);
            if (b.bend != Bend::Any && b.bend != n.bend) return;
            const double patch = noise(seed, p.x, p.z);
            const double d = n.distance + (patch - 0.5) * double(b.fade);
            const double inside = std::min(d - double(b.from), double(b.to) - d);
            const double fade = b.fade > 0 ? smooth(0.5 + inside / (2 * double(b.fade))) : double(inside >= 0);
            const double weight = fade * double(b.density) * (0.25 + 0.75 * patch);
            if (p.rank >= weight) return;
            BankGround g{float(n.height), {0,1,0}};
            if (ground && !ground(p.x, p.z, g)) return;
            const Vec3 up = scene::normalize(g.normal);
            const double slope = dm::acos(std::clamp(double(up.y), 0.0, 1.0)) * (180 / std::numbers::pi);
            if (slope < double(b.low) || slope > double(b.high)) return;
            if (mask) {
                if (!b.plant.empty() && (n.distance < 0 || double(g.height) + 0.03 < n.height)) return;
                const double pick = share_of(mix(seed,p.key));
                if (!b.layer.empty() && pick >= weight) return;
                const double growth = std::min(1.0,double(b.small) + double(b.large-b.small)*pick);
                const auto density = core::saturate_cast<std::uint8_t>(weight*255);
                if (density) chunk.marks.push_back({i,j,k,density,core::saturate_cast<std::uint8_t>(growth*255),0});
                return;
            }
            const auto h = mix(seed, p.key);
            BankPiece piece;
            piece.id = (tile.seed & 0xffffff0000000000ULL) | (h & 0xffffffffffULL) | scene::kFirstStableRef;
            if (edits.contains(piece.id)) return;
            piece.band = k;
            piece.variant = static_cast<std::uint32_t>(mix(h, 1) % (b.prefabs.size() * 4));
            if (n.distance < 0.18) piece.variant |= 256;
            piece.scale = (b.small + (b.large - b.small) * float(share_of(mix(h, 2)))) * float(0.65 + 0.35 * fade);
            const auto& name = b.prefabs[(piece.variant & 255) / 4];
            const bool block = name == "block";
            const int cx = core::saturate_cast<int>(std::floor(p.x)), cz = core::saturate_cast<int>(std::floor(p.z));
            double nearest = 1e30;
            std::uint32_t neighbour = 4;
            if (cx <= INT_MIN+2 || cz <= INT_MIN+2 || cx >= INT_MAX-2 || cz >= INT_MAX-2) return;
            for (int x = cx-1; x <= cx+1; ++x) for (int z = cz-1; z <= cz+1; ++z) {
                auto it = occupied.find({x,z});
                if (it == occupied.end()) continue;
                for (auto index : it->second) {
                    const auto& q = chunk.pieces[index];
                    const double dx = p.x - double(q.position.x), dz = p.z - double(q.position.z), r = 0.36 * double(q.scale + piece.scale);
                    if (dx*dx + dz*dz < r*r) return;
                    if (dx*dx + dz*dz < nearest) {
                        nearest = dx*dx + dz*dz;
                        neighbour = q.variant%4;
                    }
                }
            }
            if (piece.variant%4 == neighbour) piece.variant ^= 1;
            const double yaw = block ? n.yaw : share_of(mix(h,3)) * 2 * std::numbers::pi;
            piece.rotation = rotation(up, yaw);
            piece.position = {float(p.x), g.height - b.sink, float(p.z)};
            count(piece, chunk.pieces.size());
            chunk.pieces.push_back(piece);
        };
        std::vector<Place> points;
        for (const auto& e : tile.edges) {
            const double r = reach(b);
            const double x0 = std::max(tile.x, double(std::min(e.a.x,e.b.x))-r), x1 = std::min(tile.x + tile.size, double(std::max(e.a.x,e.b.x))+r);
            const double z0 = std::max(tile.z, double(std::min(e.a.z,e.b.z))-r), z1 = std::min(tile.z + tile.size, double(std::max(e.a.z,e.b.z))+r);
            if (x1 <= x0 || z1 <= z0) continue;
            if (mask) {
                const double step = tile.size / double(quads);
                for (auto j = static_cast<std::uint32_t>((z0-tile.z)/step); j < quads && tile.z + (double(j)+0.5)*step <= z1; ++j)
                    for (auto i = static_cast<std::uint32_t>((x0-tile.x)/step); i < quads && tile.x + (double(i)+0.5)*step <= x1; ++i)
                        place({(std::uint64_t{j}<<32) | i, tile.x + (double(i)+0.5)*step, tile.z + (double(j)+0.5)*step}, i, j);
            } else {
                points.clear();
                pattern.in_box(x0, z0, x1, z1, double(b.density), points);
                for (const Place& p : points) place(p, 0, 0);
            }
        }
    }
    return chunk;
}

static_assert(sizeof(BankPiece) == 48 && sizeof(BankMark) == 16 && std::endian::native == std::endian::little);
std::vector<std::uint8_t> bank_bytes(const BankChunk& c) {
    std::vector<std::uint8_t> bytes;
    const std::uint64_t head[] = {c.source, c.pieces.size(), c.marks.size()};
    put(bytes, std::span<const std::uint64_t>(head));
    put(bytes, std::span<const BankPiece>(c.pieces));
    put(bytes, std::span<const BankMark>(c.marks));
    return bytes;
}
bool read_bank_chunk(std::span<const std::uint8_t> bytes, const BankRule& rule, BankChunk& c) {
    std::uint64_t head[3];
    if (bytes.size() < sizeof head) return false;
    std::memcpy(head, bytes.data(), sizeof head);
    bytes = bytes.subspan(sizeof head);
    if (head[1] > bytes.size()/sizeof(BankPiece) || head[2] > bytes.size()/sizeof(BankMark) ||
        bytes.size() != head[1]*sizeof(BankPiece) + head[2]*sizeof(BankMark)) return false;
    BankChunk out;
    out.source = head[0];
    out.pieces.resize(static_cast<std::size_t>(head[1]));
    out.marks.resize(static_cast<std::size_t>(head[2]));
    if (!out.pieces.empty()) std::memcpy(out.pieces.data(), bytes.data(), out.pieces.size()*sizeof(BankPiece));
    if (!out.marks.empty()) std::memcpy(out.marks.data(), bytes.data()+out.pieces.size()*sizeof(BankPiece), out.marks.size()*sizeof(BankMark));
    for (const auto& p : out.pieces) {
        if ((p.band != 64 && (p.band >= rule.bands.size() || (p.variant & 255)/4 >= rule.bands[p.band].prefabs.size())) || p.variant >= 512 || !(p.scale > 0 && p.scale <= 100) ||
            !std::isfinite(p.position.x+p.position.y+p.position.z+p.rotation.x+p.rotation.y+p.rotation.z+p.rotation.w)) return false;
    }
    for (const auto& m : out.marks) if (m.band >= rule.bands.size() || !m.density || m.reserved) return false;
    c = std::move(out);
    return true;
}

}  // namespace jage::water
