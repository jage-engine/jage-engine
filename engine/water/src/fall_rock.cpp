#include "fall_rock.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/physics/physics.hpp"

namespace jage::water::detail {
namespace {
using V3 = core::Vec3d;
constexpr double kGravity = 9.81, kStep = 1.0 / 60, kAhead = 5, kBehind = 6, kAside = 4.5;

// the fall's own way out from the edge at a height below it
double path_out(const Fall& f, double down) noexcept {
    double out = 0;
    for (const FallStep& s : f.path) {
        const V3 gone = core::geo::sub(s.position, f.edge);
        out = core::geo::dot(gone, f.along);
        if (-core::geo::dot(gone, f.up) >= down) break;
    }
    return out;
}
// Each place as far out as the farthest beside it and a hand more, without the steps that makes
void grow(RockFace& face) {
    constexpr float kBefore = 0.12f;
    const std::uint32_t w = face.columns, h = face.rows;
    const auto over = [&](const std::vector<float>& from, bool most) {
        std::vector<float> to(from.size(), RockFace::kNone);
        for (std::uint32_t j = 0; j < h; ++j)
            for (std::uint32_t i = 0; i < w; ++i) {
                float best = RockFace::kNone, sum = 0;
                std::uint32_t n = 0;
                for (std::uint32_t y = j > 0 ? j - 1 : 0; y <= std::min(j + 1, h - 1); ++y)
                    for (std::uint32_t x = i > 0 ? i - 1 : 0; x <= std::min(i + 1, w - 1); ++x) {
                        const float v = from[std::size_t{y} * w + x];
                        if (v <= RockFace::kNone) continue;
                        best = std::max(best, v);
                        sum += v;
                        ++n;
                    }
                if (n > 0) to[std::size_t{j} * w + i] = most ? best : sum / static_cast<float>(n);
            }
        return to;
    };
    face.out = over(over(face.out, true), false);
    for (float& v : face.out) if (v > RockFace::kNone) v += kBefore;
}
double chance(std::uint64_t seed, std::uint64_t n) noexcept { return static_cast<double>(core::xxh64(&n, sizeof n, seed) >> 40) / 16777216.0; }
// to which side a blow throws the water there, -0.5 to 0.5: near places one way, so it fans out and opens no slot between two columns
double thrown_aside(double across, double down, std::uint64_t seed) noexcept {
    const double x = across / 1.8, y = down / 2.5, i = std::floor(x), j = std::floor(y), tx = x - i, ty = y - j, sx = tx * tx * (3 - 2 * tx), sy = ty * ty * (3 - 2 * ty);
    const auto at = [&](double a, double b) { return chance(seed, static_cast<std::uint64_t>(static_cast<std::int64_t>(a) * 8191 + static_cast<std::int64_t>(b))); };
    return (at(i, j) * (1 - sx) + at(i + 1, j) * sx) * (1 - sy) + (at(i, j + 1) * (1 - sx) + at(i + 1, j + 1) * sx) * sy - 0.5;
}
}  // namespace

double RockFace::at(double across, double down) const noexcept {
    if (columns < 2 || rows < 2) return static_cast<double>(kNone);
    const double x = (across - left) / step, y = down / drop;
    if (x < 0 || x > columns - 1.0 || y > rows - 1.0) return static_cast<double>(kNone);
    const std::uint32_t i = std::min(core::saturate_cast<std::uint32_t>(x), columns - 2), j = std::min(core::saturate_cast<std::uint32_t>(std::max(y, 0.0)), rows - 2);
    const double tx = x - i, ty = std::max(y, 0.0) - j;
    double sum = 0, weight = 0;
    for (std::uint32_t c = 0; c < 4; ++c) {
        const double w = ((c & 1u) != 0 ? tx : 1 - tx) * ((c >> 1u) != 0 ? ty : 1 - ty);
        const float v = out[std::size_t{j + (c >> 1u)} * columns + i + (c & 1u)];
        if (v <= kNone) continue;
        sum += w * static_cast<double>(v);
        weight += w;
    }
    return weight > 0.5 ? sum / weight : static_cast<double>(kNone);
}

const RockFace* RockScan::read(const ecs::World& world, const Fall& fall) {
    const RockFace* newest = whole_ ? &now_ : nullptr;
    if (way_ != fall.way) { way_ = fall.way; rest_ = 0; again_ = true; }
    if (rest_ > 0) { --rest_; return newest; }
    if (row_ == 0 && column_ == 0) {
        again_ = false;
        if (!physics::has_statics(world)) { rest_ = kRest; whole_ = false; return nullptr; }
        const double half = 0.5 * std::max(fall.width, fall.width_foot) + kAside;
        next_.step = std::max(0.25, half / 48);
        next_.drop = std::max(0.25, fall.height / 160);
        next_.columns = core::saturate_cast<std::uint32_t>(std::ceil(2 * half / next_.step)) + 1;
        next_.rows = core::saturate_cast<std::uint32_t>(std::ceil(fall.height / next_.drop)) + 1;
        next_.left = -0.5 * next_.step * (next_.columns - 1);
        next_.out.assign(std::size_t{next_.columns} * next_.rows, RockFace::kNone);
        any_ = false;
    }
    for (std::uint32_t n = 0; n < kRays; ++n) {
        const double down = std::max(row_ * next_.drop, 0.05), across = next_.left + column_ * next_.step, from = path_out(fall, down) + kAhead;
        const V3 aside = core::geo::scale(fall.across, across), out = core::geo::scale(fall.along, from);
        const V3 at = core::geo::sub(core::geo::add(fall.edge, core::geo::add(aside, out)), core::geo::scale(fall.up, down));
        physics::Hit hit;
        const float far = static_cast<float>(from + kBehind);
        if (physics::static_ray(world, {static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(at.z)}, {static_cast<float>(-fall.along.x), static_cast<float>(-fall.along.y), static_cast<float>(-fall.along.z)}, far, physics::kAllLayers, hit) &&
            hit.distance > 0) {
            next_.out[std::size_t{row_} * next_.columns + column_] = static_cast<float>(from) - hit.distance;
            any_ = true;
        }
        if (++column_ < next_.columns) continue;
        column_ = 0;
        if (++row_ < next_.rows) continue;
        row_ = 0;
        rest_ = again_ ? 0 : kRest;
        whole_ = any_;
        if (!any_) return nullptr;
        // a millimetre is no other rock
        std::vector<std::int32_t> rounded(next_.out.size());
        std::transform(next_.out.begin(), next_.out.end(), rounded.begin(), [](float v) { return core::saturate_cast<std::int32_t>(v * 100); });
        next_.key = core::xxh64(rounded.data(), rounded.size() * sizeof(std::int32_t), next_.columns);
        if (next_.key != now_.key) {
            grow(next_);
            std::swap(now_, next_);
        }
        return &now_;
    }
    return newest;
}

double whole_until(const Fall& f) noexcept {
    const double v = f.discharge / std::max(f.breaks, 1e-6);
    return std::max(0.0, (v * v - f.launch * f.launch) / (2 * kGravity));
}

WaterWay water_way(const Fall& f, const RockFace& face, const WaterStart& start, double closed, std::uint64_t seed, std::vector<Ledge>* struck) {
    WaterWay way;
    WaterWay::Step s;
    s.across = start.across;
    s.down = start.down;
    s.v_out = start.launch;
    s.v_across = start.aside;
    s.air = start.down <= 0;
    const double clings = start.clings, down = start.down;
    if (!s.air) {
        const double rock = face.at(s.across, s.down);
        if (rock <= static_cast<double>(RockFace::kNone)) return way;
        s.out = rock + 0.04;
        s.v_out = 0;
        s.v_down = start.launch;
    }
    const double rock_drag = kGravity / 144.0, gap = 0.08 + 0.10 * (1 - clings), whole = whole_until(f);
    constexpr double kSteepest = 3;  // metres out a metre down: no surface counts as steeper
    constexpr double kWall = 0.45;  // rock that stands out so far beyond the water is a wall beside it, no ledge below it
    const double soon = 0.3 * closed;  // until then the river's own surface is the water
    double burst = 0, most = 0;
    way.steps.push_back(s);
    while (s.down < f.height && way.steps.size() < 900) {
        const double speed = std::sqrt(s.v_across * s.v_across + s.v_down * s.v_down + s.v_out * s.v_out), fastest = start.drops && s.down > whole ? kDropSpeed : f.terminal, drag = (s.air ? kGravity / (fastest * fastest) : rock_drag) * speed;
        s.v_down += (kGravity - drag * s.v_down) * kStep;
        // the air goes along with the water, most of it to the sides and ahead
        s.v_across -= (0.3 * drag + (s.air ? 0.0 : 1.5)) * s.v_across * kStep;
        if (s.air && s.seconds > closed) s.v_across += start.fans * kStep;
        s.v_out -= 0.3 * drag * s.v_out * kStep;
        const double was_across = s.across, was_down = s.down, was_out = s.out;
        s.across += s.v_across * kStep;
        s.down += std::max(s.v_down, 0.3) * kStep;
        s.out += s.v_out * kStep;
        s.seconds += kStep;
        s.air = true;
        // the farthest rock it passes in the step, or fast water would go through a ledge's lip
        const auto passed = [&](double across) { return std::max({face.at(across, s.down), face.at(across, 0.5 * (s.down + was_down)), face.at(across, was_down + 0.1 * (s.down - was_down))}); };
        double rock = passed(s.across);
        if (rock > s.out + kWall && face.at(was_across, s.down) < s.out + kWall) {
            s.across = was_across;
            s.v_across *= -0.2;
            rock = passed(s.across);
        }
        const auto blow = [&](double into) {
            if (into <= 1.5) return;
            // it scatters the water to both sides, and tears it
            s.v_across += thrown_aside(s.across, s.down, seed) * 0.28 * into * (1 - 0.5 * clings);
            burst += 0.5 * std::min(1.0, into / 7);
            if (struck != nullptr && into > 2.5 && s.down < f.height - 1.5) struck->push_back({s.across, s.down, s.out, into});
        };
        // off a surface by its normal; how fast it went into it
        const auto bounce = [&](double nx, double ny, double nz) {
            const double into = -(s.v_across * nx + s.v_down * ny + s.v_out * nz);
            if (into <= 0) return into;
            const double back = (1 + 0.32 * (1 - clings)) * into, rough = 1 - 0.3 * std::min(1.0, into / 9);
            s.v_across = (s.v_across + back * nx) * rough;
            s.v_down = (s.v_down + back * ny) * rough;
            s.v_out = (s.v_out + back * nz) * rough;
            return into;
        };
        if (s.seconds > soon && rock + gap > s.out + 0.15) {
            // the top of a ledge: out over it first, then down
            const double into = s.v_down;
            s.down = std::min(s.down, was_down + 0.01);
            s.out = std::min(rock + gap, was_out + std::clamp(0.5 * speed * kStep, 0.06, 0.25));
            s.air = clings < 0.5;
            bounce(0, -kSteepest / std::sqrt(1 + kSteepest * kSteepest), 1 / std::sqrt(1 + kSteepest * kSteepest));
            s.v_down = std::min(s.v_down, 0.3);
            blow(into);
        } else if (s.seconds > soon && rock > static_cast<double>(RockFace::kNone) && s.out < rock + gap) {
            // the surface's own slope across and down
            const double sx = std::clamp((face.at(s.across + 0.3, s.down) - face.at(s.across - 0.3, s.down)) / 0.6, -kSteepest, kSteepest), sy = std::clamp((face.at(s.across, s.down + 0.25) - face.at(s.across, s.down - 0.25)) / 0.5, -kSteepest, kSteepest);
            const double l = std::sqrt(1 + sx * sx + sy * sy);
            s.out = rock + gap;
            s.air = clings < 0.5;
            blow(bounce(-sx / l, -sy / l, 1 / l));
        }
        burst *= 1 - 0.4 * kStep;
        // what has come apart stays apart, also where a ledge slows it down and gathers it
        const double thin = f.breaks * std::max(speed, 0.5) / std::max(f.discharge, 1e-6), parted = thin * thin;
        most = std::max(most, parted);
        s.torn = 1.6 * burst + (most - parted) + (down > 0 ? 0.8 : 0.0);
        way.steps.push_back(s);
    }
    return way;
}

std::array<Ledge, 4> strongest(const std::vector<Ledge>& struck) {
    // the blows of a metre and a half gather in one place
    struct Heap { Ledge sum; double weight = 0; };
    std::vector<Heap> heaps;
    for (const Ledge& l : struck) {
        const auto it = std::find_if(heaps.begin(), heaps.end(), [&](const Heap& h) { return std::hypot(h.sum.across / h.weight - l.across, h.sum.down / h.weight - l.down) < 1.5; });
        Heap& h = it == heaps.end() ? heaps.emplace_back() : *it;
        h.sum.across += l.across * l.hit; h.sum.down += l.down * l.hit; h.sum.out += l.out * l.hit;
        h.sum.hit = std::max(h.sum.hit, l.hit);
        h.weight += l.hit;
    }
    std::stable_sort(heaps.begin(), heaps.end(), [](const Heap& a, const Heap& b) { return a.weight > b.weight; });
    std::array<Ledge, 4> out{};
    for (std::size_t i = 0; i < std::min(out.size(), heaps.size()); ++i) out[i] = {heaps[i].sum.across / heaps[i].weight, heaps[i].sum.down / heaps[i].weight, heaps[i].sum.out / heaps[i].weight, heaps[i].sum.hit};
    return out;
}
}  // namespace jage::water::detail
