// source: own, manual 15 "Scene clipmap scenes"

// The scene clipmap's light walk (manual 15, "Scene clipmap", the light walk).
#include "jage/renderer/scene_clipmap_walk.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

namespace jage::renderer {

namespace {
// rounds until `left` of a geometric series of ratio `albedo` remains
std::uint32_t rounds_until(double albedo, double left) noexcept {
    const double rho = std::min(albedo, 0.9);
    if (!(rho > 0.0)) return 0;
    return core::saturate_cast<std::uint32_t>(std::ceil(core::detmath::log(left) / core::detmath::log(rho) - 1e-9));
}
// the smallest sphere through the far sides of two
ClipmapEventBound sphere_around(const ClipmapEventBound& a, const ClipmapEventBound& b) noexcept {
    if (!(a.radius > 0)) return b;
    if (!(b.radius > 0)) return a;
    double d2 = 0;
    for (std::size_t k = 0; k < 3; ++k) d2 += (b.centre[k] - a.centre[k]) * (b.centre[k] - a.centre[k]);
    const double d = std::sqrt(d2);
    if (d + b.radius <= a.radius) return a;
    if (d + a.radius <= b.radius) return b;
    ClipmapEventBound out;
    out.radius = (d + a.radius + b.radius) * 0.5;
    for (std::size_t k = 0; k < 3; ++k) out.centre[k] = a.centre[k] + (b.centre[k] - a.centre[k]) * ((out.radius - a.radius) / d);
    return out;
}
bool same_brick(const ClipmapWalkBrick& a, const ClipmapWalkBrick& b) noexcept { return a.level == b.level && a.brick == b.brick; }
bool brick_key_before(const ClipmapWalkBrick& a, const ClipmapWalkBrick& b) noexcept { return a.level != b.level ? a.level < b.level : a.brick < b.brick; }
}  // namespace

bool clipmap_walk_before(const ClipmapWalkBrick& a, const ClipmapWalkBrick& b) noexcept {
    return a.level != b.level ? a.level < b.level : a.distance != b.distance ? a.distance < b.distance : a.brick < b.brick;
}

std::uint32_t clipmap_event_rounds(double albedo) noexcept { return std::clamp<std::uint32_t>(1u + rounds_until(albedo, 0.03), 4u, 16u); }

std::uint32_t clipmap_event_share(std::uint32_t bricks) noexcept { return bricks > bricks / 4 + 1 ? bricks - bricks / 4 - 1 : 1u; }

std::uint32_t clipmap_response_frames(std::uint32_t set_bricks, std::uint32_t bricks, double albedo) noexcept {
    const std::uint32_t share = clipmap_event_share(bricks);
    return (1u + rounds_until(albedo, 0.1)) * ((set_bricks + share - 1) / share);
}

void ClipmapRaySets::take(std::uint32_t most) noexcept {
    if (sets == 0 || renew > 0 || most <= 1) {
        sets = 1;
        turn = 0;
        if (renew > 0) --renew;
        return;
    }
    sets = static_cast<std::uint8_t>(std::min(sets + 1u, std::min(most, kClipmapMeanSets)));
    turn = static_cast<std::uint8_t>((turn + 1u) % kClipmapTurns);
}

void ClipmapLightWalk::clear() {
    const std::uint32_t refine = refine_;
    *this = ClipmapLightWalk{};
    refine_ = refine;
}

void ClipmapLightWalk::mark(ClipmapWalkQueue queue, std::uint64_t id, std::vector<ClipmapWalkBrick> bricks, double albedo, const ClipmapEventBound& bound) {
    if (bricks.empty()) return;
    std::uint32_t rounds = clipmap_event_rounds(albedo);
    ClipmapEventBound around = bound;
    auto it = std::find_if(sets_.begin(), sets_.end(), [&](const Set& s) { return s.queue == queue && s.id == id; });
    if (it == sets_.end() && queue != ClipmapWalkQueue::Moving) {
        // past the queue's size the newest set takes the bricks as well, at the most rounds of the two and within one bound
        std::uint32_t count = 0;
        for (const Set& s : sets_) if (s.queue == queue) ++count;
        if (count >= kClipmapEventSets) {
            for (auto last = sets_.rbegin(); last != sets_.rend(); ++last) {
                if (last->queue != queue) continue;
                bricks.insert(bricks.end(), last->bricks.begin(), last->bricks.end());
                rounds = std::max(rounds, last->full);
                around = sphere_around(around, last->bound);
                it = std::next(last).base();
                break;
            }
        }
    }
    std::sort(bricks.begin(), bricks.end(), brick_key_before);
    bricks.erase(std::unique(bricks.begin(), bricks.end(), same_brick), bricks.end());
    if (it == sets_.end()) { sets_.push_back(Set{}); it = std::prev(sets_.end()); it->queue = queue; it->id = id; }
    // the round that runs keeps the bricks behind the one it reached until it ends
    std::vector<ClipmapWalkBrick> kept;
    if (it->started) {
        for (const std::vector<ClipmapWalkBrick>* old : {&it->bricks, &it->carry})
            for (const ClipmapWalkBrick& b : *old)
                if (clipmap_walk_before(it->reached, b) && !std::binary_search(bricks.begin(), bricks.end(), b, brick_key_before)) kept.push_back(b);
        std::sort(kept.begin(), kept.end(), clipmap_walk_before);
        kept.erase(std::unique(kept.begin(), kept.end(), same_brick), kept.end());
    }
    std::sort(bricks.begin(), bricks.end(), clipmap_walk_before);
    it->bricks = std::move(bricks);
    it->carry = std::move(kept);
    it->rounds = it->full = rounds;
    it->bound = around;
    owe_walks(refine_);
}

void ClipmapLightWalk::owe_walks(std::uint32_t walks) {
    const std::uint32_t with = walks + (running_ ? 1u : 0u);
    owed_ = std::max(owed_, with);
    if (walks > refine_) all_owed_ = std::max(all_owed_, with);
}

std::uint32_t ClipmapLightWalk::sets_owing(ClipmapWalkQueue queue) const noexcept {
    std::uint32_t n = 0;
    for (const Set& s : sets_) if (s.queue == queue && s.rounds > 0) ++n;
    return n;
}
std::uint32_t ClipmapLightWalk::bricks_owing(ClipmapWalkQueue queue) const noexcept {
    std::uint32_t n = 0;
    for (const Set& s : sets_) if (s.queue == queue && s.rounds > 0) n += static_cast<std::uint32_t>(s.bricks.size());
    return n;
}
std::uint32_t ClipmapLightWalk::rounds_owing(ClipmapWalkQueue queue, std::uint64_t id) const noexcept {
    for (const Set& s : sets_) if (s.queue == queue && s.id == id) return s.rounds;
    return 0;
}
std::uint32_t ClipmapLightWalk::most_rounds(ClipmapWalkQueue queue) const noexcept {
    std::uint32_t n = 0;
    for (const Set& s : sets_) if (s.queue == queue) n = std::max(n, s.rounds);
    return n;
}
bool ClipmapLightWalk::idle() const noexcept { return sets_.empty() && owed_ == 0 && !running_; }

std::vector<ClipmapEventBound> ClipmapLightWalk::bounds(const std::array<double, 3>& camera) const {
    struct Near { double d2; ClipmapEventBound b; std::size_t at; };
    std::vector<Near> near;
    for (std::size_t i = 0; i < sets_.size(); ++i) {
        const Set& s = sets_[i];
        if (s.rounds == 0 || !(s.bound.radius > 0)) continue;
        double d2 = 0;
        for (std::size_t k = 0; k < 3; ++k) d2 += (s.bound.centre[k] - camera[k]) * (s.bound.centre[k] - camera[k]);
        near.push_back({d2, s.bound, i});
    }
    std::sort(near.begin(), near.end(), [](const Near& a, const Near& b) { return a.d2 != b.d2 ? a.d2 < b.d2 : a.at < b.at; });
    std::vector<ClipmapEventBound> out;
    if (near.size() <= 4) {
        for (const Near& n : near) out.push_back(n.b);
        return out;
    }
    // one sphere around all: the box of the spheres, its centre and the farthest sphere's edge
    std::array<double, 3> lo = near[0].b.centre, hi = near[0].b.centre;
    for (const Near& n : near) for (std::size_t k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], n.b.centre[k] - n.b.radius); hi[k] = std::max(hi[k], n.b.centre[k] + n.b.radius); }
    ClipmapEventBound all;
    for (std::size_t k = 0; k < 3; ++k) all.centre[k] = (lo[k] + hi[k]) * 0.5;
    for (const Near& n : near) {
        double d2 = 0;
        for (std::size_t k = 0; k < 3; ++k) d2 += (n.b.centre[k] - all.centre[k]) * (n.b.centre[k] - all.centre[k]);
        all.radius = std::max(all.radius, std::sqrt(d2) + n.b.radius);
    }
    out.push_back(all);
    return out;
}

bool ClipmapLightWalk::taken(const ClipmapWalkBrick& b) const { return std::binary_search(frame_.begin(), frame_.end(), b, brick_key_before); }

std::uint32_t ClipmapLightWalk::take_sets(ClipmapWalkQueue queue, std::uint32_t limit, const State& state, std::vector<ClipmapWalkBrick>& out) {
    std::uint32_t got = 0;
    const std::size_t count = sets_.size();
    std::vector<ClipmapWalkBrick> round;
    for (std::size_t step = 0; step < count && got < limit; ++step) {
        Set& s = sets_[(next_set_ + step) % count];
        if (s.queue != queue || s.rounds == 0 || s.ended) continue;
        // the running round goes on behind the brick it reached, over the set as it is now and the bricks it kept
        const std::vector<ClipmapWalkBrick>* list = &s.bricks;
        if (!s.carry.empty()) {
            round.resize(s.bricks.size() + s.carry.size());
            std::merge(s.bricks.begin(), s.bricks.end(), s.carry.begin(), s.carry.end(), round.begin(), clipmap_walk_before);
            list = &round;
        }
        auto it = s.started ? std::upper_bound(list->begin(), list->end(), s.reached, clipmap_walk_before) : list->begin();
        bool waits = false;
        for (; it != list->end() && got < limit; ++it) {
            if (taken(*it)) { s.reached = *it; s.started = true; continue; }
            const ClipmapWalkState st = state(*it);
            if (st == ClipmapWalkState::Wait) { waits = true; break; }
            s.reached = *it;
            s.started = true;
            if (st == ClipmapWalkState::Skip) continue;
            out.push_back(*it);
            frame_.insert(std::upper_bound(frame_.begin(), frame_.end(), *it, brick_key_before), *it);
            ++got;
        }
        if (it == list->end() && !waits) {
            // at most one round of a set ends in a frame, so no brick is lit twice in one dispatch
            s.started = false;
            s.carry.clear();
            --s.rounds;
            s.ended = true;
            if (s.rounds == 0) owe_walks(refine_);
        }
    }
    return got;
}

std::uint32_t ClipmapLightWalk::take_background(std::uint32_t limit, const State& state, const Order& order, std::vector<ClipmapWalkBrick>& out) {
    std::uint32_t got = 0;
    if (walk_ended_ || limit == 0 || (!running_ && owed_ == 0)) return 0;
    if (!running_) {
        background_.clear();
        order(background_);
        std::sort(background_.begin(), background_.end(), clipmap_walk_before);
        cursor_ = 0;
        running_ = true;
    }
    for (; cursor_ < background_.size() && got < limit; ++cursor_) {
        const ClipmapWalkBrick& b = background_[cursor_];
        if (taken(b) || state(b) != ClipmapWalkState::Take) continue;
        out.push_back(b);
        frame_.insert(std::upper_bound(frame_.begin(), frame_.end(), b, brick_key_before), b);
        ++got;
    }
    if (cursor_ < background_.size()) return got;
    running_ = false;
    if (owed_ > 0) --owed_;
    if (all_owed_ > 0) --all_owed_;
    walk_ended_ = true;
    return got;
}

ClipmapWalkShares ClipmapLightWalk::take(std::uint32_t bricks, const State& state, const Order& order, std::vector<ClipmapWalkBrick>& out) {
    ClipmapWalkShares shares;
    frame_.clear();
    walk_ended_ = false;
    for (Set& s : sets_) s.ended = false;
    if (bricks == 0) return shares;
    const bool background = running_ || owed_ > 0;
    // the moving boxes give way to an event that waits and to the walks a change of all light owes
    const bool events = sets_owing(ClipmapWalkQueue::Events) > 0 || sets_owing(ClipmapWalkQueue::Scrolled) > 0 || all_owed_ > 0;
    const std::uint32_t reserve = background ? 1u : 0u;
    // the moving boxes take a quarter then; the events all but one brick of the rest; the background the rest
    shares.moving = take_sets(ClipmapWalkQueue::Moving, events ? std::min(bricks / 4, bricks - reserve) : bricks - reserve, state, out);
    shares.events = take_sets(ClipmapWalkQueue::Events, bricks - reserve - shares.moving, state, out);
    shares.events += take_sets(ClipmapWalkQueue::Scrolled, bricks - reserve - shares.moving - shares.events, state, out);
    shares.background = take_background(bricks - shares.moving - shares.events, state, order, out);
    // a share nobody used goes back to the first queue
    const std::uint32_t used = shares.moving + shares.events + shares.background;
    if (used < bricks) shares.moving += take_sets(ClipmapWalkQueue::Moving, bricks - used, state, out);
    if (!sets_.empty()) next_set_ = (next_set_ + 1) % sets_.size();
    // a set that owes nothing is gone
    const std::size_t before = sets_.size();
    sets_.erase(std::remove_if(sets_.begin(), sets_.end(), [](const Set& s) { return s.rounds == 0; }), sets_.end());
    if (sets_.size() != before) next_set_ = 0;
    return shares;
}

}  // namespace jage::renderer
