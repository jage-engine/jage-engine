#pragma once
#include "junction_draw.hpp"
#include "jage/core/rng.hpp"

namespace {

[[nodiscard]] double apart(double a, double b) {
    const double d = std::fabs(a - b) - 2.0 * kPi * std::floor(std::fabs(a - b) / (2.0 * kPi));
    return std::min(d, 2.0 * kPi - d);
}

// Steep: ground of up to 15 % and arms up to 5 % off it. Town: ground of up to 7 %, arms up to 2 % off it, so 9 % at most,
// and at the junction their heights differ by up to 0.5 m.
enum class Climbs : std::uint8_t { steep, town };

[[nodiscard]] Junction random_set(std::uint64_t seed, Climbs climbs = Climbs::steep) {
    auto rng = jage::core::Rng::stream(seed, "roads.junction");
    Junction out;
    const double pick = rng.uniform();
    const std::size_t count = pick < 0.08 ? 2 : pick < 0.38 ? 3 : pick < 0.68 ? 4 : pick < 0.86 ? 5 : 6;
    const double base = rng.uniform(0, 2 * kPi);
    std::vector<double> angles;
    while (angles.size() < count) {
        double angle = 0;
        if (!angles.empty() && rng.chance(0.5)) {
            const double from = angles[static_cast<std::size_t>(rng.below(angles.size()))];
            const double sign = rng.chance(0.5) ? 1.0 : -1.0;
            angle = from + sign * radians(rng.uniform(5, 20));
        } else {
            angle = base + rng.uniform(0, 2 * kPi);
        }
        // nearer than 5 degrees two ways run beside each other all along
        if (std::ranges::all_of(angles, [&](double other) { return apart(angle, other) >= radians(4.99); })) angles.push_back(angle);
    }
    double ring_radius = 0, ring_width = 0;
    if (rng.chance(0.28)) {
        ring_radius = rng.uniform(3.6, 22);
        ring_width = rng.uniform(4.5, std::min(9.0, ring_radius * 1.7));
    }
    const bool row = rng.chance(0.3);
    std::vector<Draw> draws;
    for (std::size_t i = 0; i < count; ++i) {
        constexpr std::array<double, 7> widths{3.0, 4.8, 5.5, 6.5, 7.0, 9.75, 13.0};
        Draw d;
        d.angle = angles[i];
        d.width = widths[static_cast<std::size_t>(rng.below(widths.size()))];
        const double left = rng.uniform(1, 4), right = rng.uniform(1, 4);
        d.walk_left = rng.chance(0.7) ? left : 0;
        d.walk_right = rng.chance(0.7) ? right : 0;
        double from = ring_radius, along = d.angle;
        if (row && i > 0 && ring_radius <= 0) from = rng.uniform(0, 28), along = angles[0];
        d.x = dm::cos(along) * from;
        d.y = dm::sin(along) * from;
        const double bend = rng.uniform(-1, 1);
        d.bend = bend / rng.uniform(40, 200);
        draws.push_back(d);
    }
    // an arm is as long as it takes to be alone
    for (Draw& q : draws) {
        double least = 45;
        bool beside = false;
        for (const Draw& r : draws) {
            if (&q == &r) continue;
            const double d = apart(q.angle, r.angle), need = (q.width + r.width) / 2 + 2 * std::max({q.walk_left, q.walk_right, r.walk_left, r.walk_right}) + 4;
            if (d < radians(60)) beside = true, least = std::max(least, std::min(230.0, need / dm::sin(std::max(d, radians(5))) + 12));
        }
        q.length = least;
        if (least >= 70) q.bend *= 0.15;
        else if (beside) q.bend *= 0.3;
    }
    auto town = jage::core::Rng::stream(seed, "roads.junction.town");
    const double steep = rng.uniform(0, 0.15), climb = climbs == Climbs::town ? town.uniform(0, 0.07) : steep;
    const Slope slope{climb * dm::cos(base * 3), climb * dm::sin(base * 3), 0, 0};
    for (std::size_t i = 0; i < count; ++i) {
        Slope own = slope;
        own.own = (static_cast<double>((i * 7919) % 11) / 5.0 - 1.0) * 0.05;
        if (climbs == Climbs::town) own.own = town.uniform(-0.02, 0.02), own.base = town.uniform(-0.25, 0.25);
        out.arms.push_back(arm_of("w" + std::to_string(i + 1), draws[i], own, 45));
    }
    if (ring_radius > 0) {
        Arm ring = ring_arm("ring", {0, 0}, ring_radius, ring_width);
        ring.walk_left = ring.walk_right = 2;
        ring.height = [slope, ring_radius](double metre) {
            const double a = metre / ring_radius;
            return WantedHeight{ring_radius * (dm::cos(a) * slope.east + dm::sin(a) * slope.north), dm::cos(a) * slope.north - dm::sin(a) * slope.east, false};
        };
        out.arms.push_back(std::move(ring));
    }
    for (std::uint32_t i = 0; i < out.arms.size(); ++i)
        for (std::uint32_t k = 0; k < i; ++k) out.corners.push_back({i, k, rng.uniform(1, 12)});
    if (rng.chance(0.6)) {
        const Draw& on = draws[static_cast<std::size_t>(rng.below(count))];
        const Arm& arm = out.arms[static_cast<std::size_t>(&on - draws.data())];
        const double every = rng.uniform(9, 32);
        const double off = rng.uniform(-1, 1) * (on.width / 2 + 2.5);
        const double radius = rng.uniform(0.35, 1.5);
        const double clear = rng.uniform(0.3, 1);
        const double lane = rng.uniform(2.75, 3.4);
        const bool box = rng.chance(0.5);
        for (double s = rng.uniform(4, 14); s < on.length - 16; s += every) {
            const auto near = std::lower_bound(arm.points.begin(), arm.points.end(), s, [](const ArmPoint& p, double m) { return p.metre < m; });
            Thing t;
            t.id = "t" + std::to_string(out.things.size() + 1);
            t.at = {near->at.x + near->direction.z * off, near->at.z - near->direction.x * off};
            t.clear = clear;
            t.lane = lane;
            if (box) t.box_across = t.box_along = radius * 1.772, t.turn = dm::atan2(near->direction.x, near->direction.z) * 180 / kPi;
            else t.radius = radius;
            out.things.push_back(t);
        }
    }
    return out;
}

}  // namespace
