#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/label_layout.hpp"
#include "jage/ui/layout.hpp"
#include "jage/ui/painter.hpp"

namespace {
using namespace jage::ui;
constexpr LabelRect screen{10, 10, 800, 600};

struct Crowd {
    LabelScratch scratch;
    std::vector<LabelBox> boxes;
    std::vector<LabelPlace> result;
    std::vector<LabelMotion> motion;
    std::vector<LabelMotion*> pointers;
    LabelTiming timing;

    explicit Crowd(std::size_t n) : boxes(n), result(n), motion(n) {
        for (std::size_t i = 0; i < n; ++i) {
            auto& b = boxes[i];
            b.id = b.owner = i + 1;
            b.anchor = {410, 310};
            b.width = 71;
            b.height = 21;
            b.gap = 4;
            b.margin = 3;
            pointers.push_back(&motion[i]);
        }
    }

    void step(bool cut = false, std::span<const LabelRect> obstacles = {}) {
        advance_labels(boxes, pointers, obstacles, screen, true, timing, 0.01f, 2, cut, result, scratch);
    }
};

JAGE_TEST(world, priority_incumbency_depth_and_alternating_sides_decide_a_contest) {
    Crowd c(4);
    c.boxes[1].priority = 1;
    c.boxes[2].moves = 2;
    c.boxes[2].side = LabelSide::AboveThenBelow;
    c.boxes[3].moves = 1;
    c.step(true);
    JAGE_CHECK(!c.result[0].placed && c.result[1].placed && c.result[1].slot == 0);
    JAGE_CHECK(c.result[2].placed && c.result[2].slot == 1 && c.result[2].y == 314);
    JAGE_CHECK(c.result[3].placed && c.result[3].slot == 1 && c.result[3].y == 260);
    c.boxes[1].priority = 128;
    c.boxes[1].depth = 8;
    c.step();
    JAGE_CHECK(!c.result[0].placed && c.result[1].placed);
    c.step(true);
    JAGE_CHECK(c.result[0].placed && !c.result[1].placed);
}

JAGE_TEST(world, labels_avoid_keep_outs_and_foreign_anchors_and_clamp_inside_the_safe_area) {
    Crowd c(2);
    c.boxes[0].anchor = {380, 300, 60, 20};
    c.boxes[0].side = LabelSide::Centre;
    c.boxes[1].anchor = {410, 310};
    c.boxes[1].side = LabelSide::Centre;
    const LabelRect obstacle{375, 300, 1, 1};
    place_labels(c.boxes, {&obstacle, 1}, screen, true, c.result, c.scratch);
    JAGE_CHECK(!c.result[0].placed && !c.result[1].placed);
    c.step(true);
    JAGE_CHECK(c.result[0].placed && !c.result[1].placed);
    c.boxes[0].anchor.x = 1300;
    c.boxes[1].anchor.x = -100;
    c.boxes[1].clamp = true;
    c.step(true);
    JAGE_CHECK(!c.result[0].placed && c.result[1].placed && !c.result[1].in_view);
    JAGE_CHECK(c.result[1].x == 10 && std::abs(c.result[1].edge_angle) > 3);
}

JAGE_TEST(world, hysteresis_resets_on_intermittent_obstructions_and_a_cut_settles_at_once) {
    Crowd c(1);
    auto& m = c.motion.front();
    const std::array<LabelRect, 1> block{{screen}};
    for (int i = 0; i < 29; ++i) c.step();
    JAGE_CHECK(!m.shown);
    for (int i = 0; i < 25; ++i) c.step();
    JAGE_CHECK(m.shown && m.opacity == 1);
    for (int i = 0; i < 100; ++i) {
        c.step(false, block);
        c.step();
        JAGE_CHECK(m.shown);
    }
    for (int i = 0; i < 19; ++i) c.step(false, block);
    JAGE_CHECK(m.shown);
    for (int i = 0; i < 20; ++i) c.step(false, block);
    JAGE_CHECK(!m.shown && m.opacity == 0);
    c.step(true);
    JAGE_CHECK(m.shown && m.visible.placed && m.opacity == 1);
}

JAGE_TEST(world, a_lost_margin_causes_a_glide_while_the_anchor_moves_immediately) {
    Crowd c(1);
    c.boxes.front().moves = 1;
    c.step(true);
    auto& m = c.motion.front();
    const float start = m.visible.y;
    const std::array<LabelRect, 1> obstacle{{{400, start + 22, 10, 3}}};
    for (int i = 0; i < 59; ++i) c.step(false, obstacle);
    JAGE_CHECK(start == m.visible.y);
    float last = start;
    for (int i = 0; i < 25; ++i) {
        c.boxes[0].anchor.x += 1;
        const float x = m.visible.x;
        c.step(false, obstacle);
        JAGE_CHECK(m.visible.placed && m.visible.x == x + 1 && m.visible.y <= last && last - m.visible.y <= 2.5f);
        last = m.visible.y;
    }
    JAGE_CHECK(last == start - 25);
}

JAGE_TEST(world, moving_rounded_plates_never_overlap_or_switch_state_twice_in_one_interval) {
    Crowd c(48);
    for (unsigned seed = 1; seed <= 64; ++seed) {
        unsigned value = seed;
        const auto next = [&]() { value = value * 1664525u + 1013904223u; return value >> 16; };
        for (auto& b : c.boxes) {
            b.anchor = {static_cast<float>(next() % 600), static_cast<float>(next() % 450)};
            b.priority = static_cast<std::uint8_t>(next() % 3);
            b.margin = 0;
            b.moves = 4;
            b.clamp = next() % 2 == 0;
        }
        std::array<int, 48> changed{};
        std::array<bool, 48> shown{};
        changed.fill(-100);
        for (int frame = 0; frame < 180; ++frame) {
            for (auto& b : c.boxes) {
                b.anchor.x += 1.7f * std::cos(static_cast<float>(b.id) + static_cast<float>(frame) * 0.017f);
                b.anchor.y += 0.3f;
            }
            c.step(frame == 0);
            for (std::size_t i = 0; i < c.motion.size(); ++i) {
                const auto& m = c.motion[i];
                if (frame && m.shown != shown[i]) {
                    JAGE_CHECK(frame - changed[i] >= 50);
                    changed[i] = frame;
                }
                shown[i] = m.shown;
                if (!m.visible.placed) continue;
                for (std::size_t j = 0; j < i; ++j) {
                    const auto& p = c.motion[j].visible;
                    if (p.placed) JAGE_CHECK(std::abs(m.visible.x - p.x) >= 71 || std::abs(m.visible.y - p.y) >= 21);
                }
            }
        }
    }
}

JAGE_TEST(world, a_thousand_labels_allocate_nothing_per_frame) {
    Crowd c(1000);
    for (std::size_t i = 0; i < c.boxes.size(); ++i) {
        auto& b = c.boxes[i];
        b.anchor = {30 + static_cast<float>(i % 40) * 19, 40 + static_cast<float>(i / 40) * 22};
    }
    c.step(true);
    c.step();
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    for (int frame = 0; frame < 300; ++frame) c.step();
    jage::test_alloc::watch = false;
    JAGE_CHECK(jage::test_alloc::count.load() == 0);
}
JAGE_TEST(world, painting_and_picking_follow_placement_without_layout) {
    Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="plate" style="position: absolute; width: 80px; height: 24px"><Button name="button" style="width: 80px; height: 24px"/></VisualElement></UI>)"));
    doc.update();
    auto& e = *doc.find("plate");
    auto* button = doc.find("button");
    e.set_placement({150, 100, 0.5f});
    JAGE_CHECK(!doc.root().layout_dirty() && pick(doc.root(), 184, 112) == button);
    doc.set_size(440, 300);
    doc.update();
    JAGE_CHECK(pick(doc.root(), 184, 112) == button);
    e.set_placement({150, 100, 0, false});
    JAGE_CHECK(pick(doc.root(), 184, 112) != button);
    e.clear_placement();
    JAGE_CHECK(pick(doc.root(), 40, 12) == button);
}

JAGE_TEST(world, moving_plates_reuse_their_letters_after_a_collision_hides_them) {
    auto fonts = std::make_shared<FontSet>();
    std::string error;
    JAGE_CHECK(load_default_fonts(*fonts, error));
    Painter painter(fonts);
    Document doc;
    doc.set_size(400, 300);
    doc.set_measure(painter.measure());
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="plate" style="position: absolute"><Label text="River patrol 12"/></VisualElement></UI>)"));
    auto* plate = doc.find("plate");
    JAGE_CHECK(plate);
    if (!plate) return;
    DrawList list;
    const auto paint = [&](bool visible) {
        plate->set_placement({150, 100, visible ? 1.0f : 0.0f, visible});
        doc.update();
        if (fonts->pending()) fonts->settle();
        painter.paint(doc, list);
    };
    for (int i = 0; i < 10; ++i) paint(true);
    JAGE_CHECK(painter.glyphs_drawn() > 0);
    jage::test_alloc::start();
    for (int i = 0; i < 300; ++i) paint(i % 10 >= 5);
    const auto cost = jage::test_alloc::stop();
    std::printf("    300 frames with a crossing: %llu allocations\n", static_cast<unsigned long long>(cost.thread_count));
    JAGE_CHECK(!jage::test_alloc::counts() || cost.thread_count == 0);
    paint(false);
    JAGE_CHECK(!painter.glyphs_drawn() && painter.text_blocks_cached() == 1);
    doc.root().clear_children();
    doc.update();
    painter.paint(doc, list);
    JAGE_CHECK(painter.text_blocks_cached() == 0);
}
}  // namespace
