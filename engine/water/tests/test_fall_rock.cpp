// water.render.fall_rock: a drawn fall before rock that stands in its way (manual 37, "Waterfalls"), without a graphics card.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "fall_render.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/test.hpp"
#include "jage/water/water.hpp"

namespace wa = jage::water;
namespace wd = jage::water::detail;
namespace e = jage::ecs;
namespace p = jage::physics;
using jage::core::Vec3d;

namespace {
// 28 m down a cliff into its own lower river
e::Entity drop(e::World& w) {
    wa::link_water_components();
    wa::link_fall_component();
    jage::spline::link_spline_components();
    p::link_physics_components();
    const e::Entity r = w.create<jage::scene::Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<jage::spline::Spline>(r)->points = {{0, 28, -48}, {0, 28, -24}, {0, 28, 0}, {0, 0, 1}, {0, 0, 24}, {0, 0, 48}};
    w.get<jage::spline::SplineSweep>(r)->profile = {{-3, 0}, {3, 0}};
    w.get<wa::Water>(r)->kind = wa::WaterKind::River;
    w.get<wa::Water>(r)->flow_speed = 1.5f;
    return r;
}
}  // namespace

// Beds of rock with sharp lips, some far out: the water runs before all of them, no two of its columns that went apart are joined by a
// drawn face, and what has come apart stays apart on a ledge.
JAGE_TEST(fall_rock, the_water_covers_every_ledge_and_parts_where_it_is_thrown_apart) {
    wa::link_water_components();
    wa::link_fall_component();
    jage::spline::link_spline_components();
    e::World w;
    const e::Entity r = w.create<jage::scene::Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<jage::spline::Spline>(r)->points = {{0, 28, -48}, {0, 28, -24}, {0, 28, 0}, {0, 0, 1}, {0, 0, 24}, {0, 0, 48}};
    w.get<jage::spline::SplineSweep>(r)->profile = {{-3, 0}, {3, 0}};
    w.get<wa::Water>(r)->kind = wa::WaterKind::River;
    w.get<wa::Water>(r)->flow_speed = 1.5f;
    const auto all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1);
    if (all == nullptr || all->falls.empty()) return;
    const wa::Fall& f = all->falls[0];
    wd::RockFace face;
    face.step = face.drop = 0.25;
    face.columns = 73;
    face.rows = 113;
    face.left = -9;
    for (std::uint32_t j = 0; j < face.rows; ++j)
        for (std::uint32_t i = 0; i < face.columns; ++i) {
            const double x = face.left + i * face.step, down = j * face.drop, bed = std::floor(down / 3.1), stands = 0.5 + 0.5 * std::sin(bed * 2.4 + 0.9 * std::floor(x / 2.3));
            face.out.push_back(static_cast<float>(down < 0.3 ? -0.2 : -0.4 + 2.4 * stands * std::clamp(1 - std::fmod(down, 3.1) / 2.2, 0.0, 1.0)));
        }
    const wd::FallMesh m = wd::sheet_mesh(f, &face);
    JAGE_CHECK(!m.indices.empty());
    double deepest = 0, widest = 0;
    std::size_t faces = 0, hidden = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const auto& a = m.vertices[m.indices[t]];
        const auto& b = m.vertices[m.indices[t + 1]];
        const auto& c = m.vertices[m.indices[t + 2]];
        const auto held = [](const auto& v) { return static_cast<double>(v.color >> 24u) / 255; };
        ++faces;
        for (const auto& [p, q] : {std::pair{&a, &b}, std::pair{&b, &c}, std::pair{&c, &a}}) {
            if (std::fabs(static_cast<double>(p->v0) - static_cast<double>(q->v0)) < 1e-3 && held(*p) * held(*q) > 0)
                widest = std::max(widest, std::hypot(static_cast<double>(p->px) - static_cast<double>(q->px), static_cast<double>(p->pz) - static_cast<double>(q->pz)));
            // the rock is given in the fall's own frame
            const double px = 0.5 * (static_cast<double>(p->px) + static_cast<double>(q->px)) - f.edge.x, pz = 0.5 * (static_cast<double>(p->pz) + static_cast<double>(q->pz)) - f.edge.z;
            const double x = px * f.across.x + pz * f.across.z, down = f.edge.y - 0.5 * (static_cast<double>(p->py) + static_cast<double>(q->py)), out = px * f.along.x + pz * f.along.z;
            const double rock = face.at(x, down);
            if (down < 0.5 || down > 27.5 || std::min(held(*p), held(*q)) < 0.3 || rock <= static_cast<double>(wd::RockFace::kNone)) continue;
            deepest = std::max(deepest, rock - out);
            hidden += rock > out ? 1u : 0u;
        }
    }
    std::printf("    %zu faces: columns at most %.2f m apart, %zu edges behind the rock, the deepest %.2f m\n", faces, widest, hidden, deepest);
    JAGE_CHECK(widest < 1.0 && static_cast<double>(hidden) < 0.01 * static_cast<double>(faces));
}

// One even ledge below the edge throws the water, and it fans out over it: no slot opens down the middle of the sheet.
JAGE_TEST(fall_rock, an_even_ledge_opens_no_slot_in_the_sheet) {
    wa::link_water_components();
    wa::link_fall_component();
    jage::spline::link_spline_components();
    e::World w;
    const e::Entity r = w.create<jage::scene::Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<jage::spline::Spline>(r)->points = {{0, 28, -48}, {0, 28, -24}, {0, 28, 0}, {0, 0, 1}, {0, 0, 24}, {0, 0, 48}};
    w.get<jage::spline::SplineSweep>(r)->profile = {{-3, 0}, {3, 0}};
    w.get<wa::Water>(r)->kind = wa::WaterKind::River;
    w.get<wa::Water>(r)->flow_speed = 1.5f;
    const auto all = wa::falls_of(w, r);
    JAGE_CHECK(all != nullptr && !all->falls.empty());
    if (all == nullptr || all->falls.empty()) return;
    wd::RockFace face;
    face.step = face.drop = 0.25;
    face.columns = 73;
    face.rows = 113;
    face.left = -9;
    for (std::uint32_t j = 0; j < face.rows; ++j)
        for (std::uint32_t i = 0; i < face.columns; ++i) face.out.push_back(static_cast<float>(j < 3 ? -0.2 : j < 8 ? 1.6 : -0.6));
    // whatever pattern its water has: most of them once opened a slot where a column had stood a moment longer on the ledge
    wa::Fall f = all->falls[0];
    double least = 1;
    std::size_t seen = 0;
    for (f.seed = 0; f.seed < 24; ++f.seed) {
        const wd::FallMesh m = wd::sheet_mesh(f, &face);
        for (const auto& v : m.vertices) {
            if (((v.color >> 8u) & 0xFFu) != 1u || std::fabs(v.u0) > 2.2f) continue;
            least = std::min(least, static_cast<double>(v.color >> 24u) / 255);
            ++seen;
        }
    }
    std::printf("    %zu places of 24 sheets, their columns hold together to %.2f at least\n", seen, least);
    JAGE_CHECK(seen > 24000 && least > 0.9);
}

// Bug: the pattern was drawn from the edge's place in the world, so a moved origin changed every strand at once.
JAGE_TEST(fall_rock, a_sheet_keeps_its_pattern_wherever_its_river_lies) {
    e::World w;
    const e::Entity r = drop(w);
    wd::RockFace face;
    face.step = face.drop = 0.25;
    face.columns = 73;
    face.rows = 113;
    face.left = -9;
    for (std::uint32_t j = 0; j < face.rows; ++j)
        for (std::uint32_t i = 0; i < face.columns; ++i) face.out.push_back(j % 12 < 5 ? 0.9f : -0.6f);
    const auto here = wa::falls_of(w, r);
    // a turn of 70 degrees and a tilt of one
    jage::scene::Transform& t = *w.get<jage::scene::Transform>(r);
    t.position = {500, -30, 700};
    t.rotation = {0.00715f, 0.57355f, -0.005f, 0.8191f};
    const auto there = wa::falls_of(w, r);
    JAGE_CHECK(here != nullptr && there != nullptr && here->falls.size() == 1 && there->falls.size() == 1);
    if (here == nullptr || there == nullptr || here->falls.empty() || there->falls.empty()) return;
    const wa::Fall &a = here->falls[0], &b = there->falls[0];
    for (const wd::RockFace* rock : {static_cast<const wd::RockFace*>(nullptr), static_cast<const wd::RockFace*>(&face)}) {
        const wd::FallMesh m = wd::sheet_mesh(a, rock), n = wd::sheet_mesh(b, rock);
        JAGE_CHECK(!m.vertices.empty() && m.vertices.size() == n.vertices.size() && m.indices == n.indices);
        double worst = 0;
        for (std::size_t k = 0; k < std::min(m.vertices.size(), n.vertices.size()); ++k) {
            const auto in_its_frame = [](const wa::Fall& f, const auto& v) {
                const Vec3d q = jage::core::geo::sub({static_cast<double>(v.px), static_cast<double>(v.py), static_cast<double>(v.pz)}, f.edge);
                return Vec3d{jage::core::geo::dot(q, f.across), jage::core::geo::dot(q, f.up), jage::core::geo::dot(q, f.along)};
            };
            worst = std::max(worst, jage::core::geo::length(jage::core::geo::sub(in_its_frame(a, m.vertices[k]), in_its_frame(b, n.vertices[k]))));
            worst = std::max(worst, std::fabs(static_cast<double>(m.vertices[k].v0) - static_cast<double>(n.vertices[k].v0)));
        }
        std::printf("    %zu vertices %s rock, the farthest %.5f m from its place\n", m.vertices.size(), rock != nullptr ? "before" : "without", worst);
        JAGE_CHECK(worst < 0.002);
    }
    jage::spline::release(w);
}

// A pool that rises by a hand's breadth, and what shows beside the sheet, keep its mesh; another way or another rock does not.
JAGE_TEST(fall_rock, a_sheet_is_made_anew_only_for_its_own_shape) {
    e::World w;
    const auto all = wa::falls_of(w, drop(w));
    JAGE_CHECK(all != nullptr && !all->falls.empty());
    if (all == nullptr || all->falls.empty()) return;
    wa::Fall f = all->falls[0];
    f.height = 27.99;
    const std::uint64_t key = wd::sheet_key(f, nullptr);
    f.foam = 0.1; f.spray = 2; f.landing.y += 0.03; f.height -= 0.03;
    JAGE_CHECK(wd::sheet_key(f, nullptr) == key);
    f.height -= 0.5;
    JAGE_CHECK(wd::sheet_key(f, nullptr) != key);
    f.height = 27.99;
    wd::RockFace face;
    face.key = 7;
    JAGE_CHECK(wd::sheet_key(f, &face) != key);
    f.way ^= 1;
    JAGE_CHECK(wd::sheet_key(f, nullptr) != key);
    jage::spline::release(w);
}

// Bug: whatever changed the answer threw the rock away, so a river that changes each frame never showed its rock.
JAGE_TEST(fall_rock, a_fall_that_changes_keeps_its_rock_until_the_next_is_read) {
    e::World w;
    const auto all = wa::falls_of(w, drop(w));
    JAGE_CHECK(all != nullptr && !all->falls.empty());
    if (all == nullptr || all->falls.empty()) return;
    const e::Entity wall = w.create<jage::scene::Transform, p::Collider>();
    w.get<jage::scene::Transform>(wall)->position = {0, 13, -1.5f};
    w.get<p::Collider>(wall)->shape = p::ShapeKind::Box;
    w.get<p::Collider>(wall)->size = {30, 26, 2};
    p::sync(w);
    wa::Fall f = all->falls[0];
    wd::RockScan scan;
    const auto frames_until = [&](double out) {
        for (int n = 1; n <= 600; ++n)
            if (const wd::RockFace* face = scan.read(w, f); face != nullptr && std::fabs(face->at(0, 14) - out) < 0.2) return n;
        return 0;
    };
    // its front stands half a metre behind the edge
    const double front = -0.5 - f.edge.z;
    const int first = frames_until(front);
    // another way each frame
    int bare = 0;
    for (int n = 0; n < 300; ++n) {
        f.way += 1;
        bare += scan.read(w, f) == nullptr ? 1 : 0;
    }
    // the rock comes forward by a metre as its way changes once more: read at once, not after the rest between two scans
    w.get<jage::scene::Transform>(wall)->position.z = -0.5f;
    p::sync(w);
    f.way += 1;
    const int again = frames_until(front + 1);
    std::printf("    the rock is there after %d frames, gone in %d of 300 with a change each, a metre nearer after %d\n", first, bare, again);
    JAGE_CHECK(first > 0 && first < 100 && bare == 0 && again > 0 && again < 150);
    // the last rock is taken away
    w.destroy(wall);
    p::sync(w);
    f.way += 1;
    int stays = 0;
    while (stays < 600 && scan.read(w, f) != nullptr) ++stays;
    JAGE_CHECK(stays < 150);
    jage::spline::release(w);
}

JAGE_TEST(fall_rock, the_distant_sheet_is_the_same_middle_layer_on_the_rock_and_in_air) {
    e::World w;
    const auto river = drop(w);
    const auto all = wa::falls_of(w, river);
    JAGE_CHECK(all && all->falls.size() == 1);
    if (!all || all->falls.empty()) return;
    wd::RockFace face;
    face.step = face.drop = 0.25;
    face.columns = 73;
    face.rows = 113;
    face.left = -9;
    face.out.assign(std::size_t{face.columns} * face.rows, -0.5f);
    const auto& fall = all->falls.front();
    for (const auto* rock : {static_cast<const wd::RockFace*>(nullptr), static_cast<const wd::RockFace*>(&face)}) {
        const auto full = wd::sheet_mesh(fall, rock);
        const auto one = wd::sheet_mesh(fall, rock, nullptr, true);
        JAGE_CHECK(!one.indices.empty() && 3 * one.indices.size() <= full.indices.size());
        std::size_t n = 0;
        for (const auto& v : full.vertices) {
            if (((v.color >> 8) & 255u) != 1) continue;
            if (n >= one.vertices.size()) break;
            const auto& other = one.vertices[n++];
            JAGE_CHECK(v.px == other.px && v.py == other.py && v.pz == other.pz && v.color == other.color && v.u0 == other.u0 && v.v0 == other.v0);
        }
        JAGE_CHECK(n == one.vertices.size());
    }
    jage::spline::release(w);
}

JAGE_TEST(fall_rock, spray_fades_without_losing_water_or_cutting_the_disc) {
    const auto close = wd::fall_detail(720, 2), middle = wd::fall_detail(360, 2), small = wd::fall_detail(140, 2);
    JAGE_CHECK(close.count[0] == 112 && close.count[1] == 28 && close.count[2] == 8);
    JAGE_CHECK(middle.count[0] == 48 && middle.count[1] == 12 && middle.count[2] == 4);
    JAGE_CHECK(small.count[0] == 20 && small.count[1] == 8 && small.count[2] == 3);
    const auto low = wd::fall_detail(720, 0), medium = wd::fall_detail(720, 1);
    JAGE_CHECK(low.count[0] == 40 && low.count[1] == 20 && low.count[2] == 8 && medium.count[0] == 96);
    for (const float pixels : {160.0f, 160.01f, 230.0f, 300.0f, 400.0f, 400.01f, 510.0f, 620.0f}) {
        const auto d = wd::fall_detail(pixels, 2);
        const auto mesh = wd::fall_pieces(d);
        JAGE_CHECK(mesh.vertices.size() == 9 * (d.count[0] + d.count[1] + d.count[2]));
        JAGE_CHECK(mesh.indices.size() == 24 * (d.count[0] + d.count[1] + d.count[2]));
        double water[3]{};
        for (std::size_t i = 0; i + 8 < mesh.vertices.size(); i += 9) {
            const auto& centre = mesh.vertices[i];
            const auto k = static_cast<std::size_t>(centre.u1);
            const float fade = centre.v0 < 0.5f ? 1.0f : centre.v0 < 1.5f ? d.middle : d.near;
            water[k] += static_cast<double>(fade * d.weight[k]);
            for (std::size_t j = 0; j < 8; ++j) {
                const auto& a = mesh.vertices[i + 1 + j];
                const auto& b = mesh.vertices[i + 1 + (j + 1) % 8];
                const auto radius = (a.px * b.py - a.py * b.px) / std::hypot(b.px - a.px, b.py - a.py);
                JAGE_CHECK(std::fabs(radius - 1.0f) < 1e-5f);
            }
        }
        JAGE_CHECK(std::fabs(water[0] - 180) < 0.001 && std::fabs(water[1] - 72) < 0.001 && std::fabs(water[2] - 32) < 0.001);
        if (pixels == 160.01f) JAGE_CHECK(d.middle < 1e-6f);
        if (pixels == 400.01f) JAGE_CHECK(d.near < 1e-6f);
    }
}
