// A figure's recorded seconds, a file people send each other: rewind::read on any bytes returns a recording every reader of it can walk, or false.
#include <limits>

#include "fuzz.hpp"
#include "jage/animation/rewind.hpp"

namespace {
namespace rw = jage::animation::rewind;

int run(std::span<const std::uint8_t> input) {
    rw::Recording r;
    std::string error;
    if (!rw::read(input, r, error)) return 0;
    (void)rw::summary_json(r);
    jage::animation::Pose model;
    for (std::size_t f = 0; f < r.frames.size(); ++f) {
        r.pose(f, model);
        (void)r.tick_of(f);
    }
    for (std::size_t t = 0; t < r.ticks.size(); ++t) {
        (void)rw::tick_json(r, t);
        (void)rw::describe(r, t);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    rw::Recording r;
    r.figure = "figure";
    r.bones = {"root", "foot"};
    r.parents = {-1, 0};
    r.feet = {1, -1};
    r.takes = {{"walk", 1, true, 1}, {"stop", 2, false, 2}};
    r.layers = {{"base", {"idle", "move"}}};
    r.events = {"step"};
    for (std::uint64_t step = 10; step < 13; ++step) {
        rw::Tick t;
        t.step = step;
        t.take = step == 12 ? 1 : 0;
        t.from_take = 0;
        t.matching = t.searched = t.ranked = true;
        t.cut = step == 12;
        t.asked_count = 3;
        t.layer_count = t.event_count = 1;
        t.layers[0].state = 1;
        t.first_row = static_cast<std::uint32_t>(r.rows.size());
        t.row_count = 2;
        r.rows.push_back({t.take, 0.1f, 0.8f, 0.3f, 0.5f, 0, jage::animation::RowRefusal::None, false});
        r.rows.push_back({0, 0.2f, 1.3f, 0.6f, 0.7f, 0, jage::animation::RowRefusal::None, true});
        r.ticks.push_back(t);
        rw::Frame f;
        f.step = step;
        f.first_target = static_cast<std::uint32_t>(r.targets.size());
        f.target_count = 1;
        f.scales = step == 11;
        f.first_scale = static_cast<std::uint32_t>(r.scales.size());
        if (f.scales) r.scales.insert(r.scales.end(), 2, {1, 2, 1});
        r.targets.emplace_back();
        r.placed.insert(r.placed.end(), 2, {});
        r.frames.push_back(f);
    }
    // a figure somebody has a question about may be drawn with a broken bone
    rw::Recording broken = r;
    broken.placed.front().t.x = std::numeric_limits<float>::quiet_NaN();
    return {rw::write(r), rw::write(broken), rw::write(rw::Recording{})};
}

}  // namespace

JAGE_FUZZ_HARNESS(animation_rewind, run, seeds);
