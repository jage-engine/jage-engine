// The recorder behind the animation systems' watcher (manual chapter 32, "Rewind").
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

#include "jage/animation/rewind.hpp"
#include "jage/animation/movement.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/version.hpp"
#include "jage/schema/types.hpp"

namespace jage::animation::rewind {
namespace {

// A queue in one block: rows go in at the end and out at the front.
template <class T> class Ring {
public:
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] std::size_t bytes() const noexcept { return room_.size() * sizeof(T); }
    [[nodiscard]] std::uint64_t gone() const noexcept { return gone_; }  // rows taken from the front since the start
    [[nodiscard]] T& operator[](std::size_t i) noexcept { return room_[(first_ + i) % room_.size()]; }
    [[nodiscard]] const T& operator[](std::size_t i) const noexcept { return room_[(first_ + i) % room_.size()]; }
    void push(const T& v) {
        if (count_ == room_.size()) grow();
        room_[(first_ + count_++) % room_.size()] = v;
    }
    void drop(std::size_t n) noexcept {
        n = std::min(n, count_);
        first_ = room_.empty() ? 0 : (first_ + n) % room_.size();
        count_ -= n;
        gone_ += n;
    }
    void drop_back(std::size_t n) noexcept { count_ -= std::min(n, count_); }
    void clear() { *this = Ring{}; }
    void copy(std::vector<T>& out) const {
        out.resize(count_);
        for (std::size_t i = 0; i < count_;) {
            const std::size_t from = (first_ + i) % room_.size(), n = std::min(count_ - i, room_.size() - from);
            std::copy_n(room_.begin() + static_cast<std::ptrdiff_t>(from), n, out.begin() + static_cast<std::ptrdiff_t>(i));
            i += n;
        }
    }

private:
    void grow() {
        std::vector<T> wider;
        copy(wider);
        wider.resize(std::max<std::size_t>(64, room_.size() + room_.size() / 4));
        room_ = std::move(wider);
        first_ = 0;
    }
    std::vector<T> room_;
    std::size_t first_ = 0, count_ = 0;
    std::uint64_t gone_ = 0;
};

struct Kept {
    ecs::Entity entity;
    std::string name;
    float seconds = kDefaultSeconds, tick_seconds = 1.0f / 60;
    bool marked = false;
    std::vector<std::string> bones;
    std::vector<int> parents;
    std::array<int, 2> feet{-1, -1};
    Pose rest;                         // of its rig, in the figure's space
    Ring<Tick> ticks;                // an event's name is a place in `event_names`
    Ring<Frame> frames;              // first_scale and first_target count from the start of the recording
    Ring<Placed> placed;
    Ring<Vec3> scales;
    Ring<SolverTarget> targets;
    std::vector<schema::StringId> event_names;
    std::vector<std::uint64_t> modifiers;  // by asset
    const Skeleton* rig = nullptr;   // of `definition`
    std::uint32_t jumps = 0;
    std::shared_ptr<const Definition> definition;
    std::vector<std::shared_ptr<const PoseDatabase>> databases;
    std::size_t databases_kept = 0;  // after the last time those without a tick went
    PastFrame past;
    Pose past_model;
    bool rewound = false;

    void forget_frames() {
        ticks.clear();
        frames.clear();
        placed.clear();
        scales.clear();
        targets.clear();
        rewound = false;
    }
    // The databases no tick kept names any more.
    void forget_databases() {
        std::vector<std::int32_t> place(databases.size(), -1);
        for (std::size_t i = 0; i < ticks.size(); ++i) if (ticks[i].database >= 0) place[static_cast<std::size_t>(ticks[i].database)] = 0;
        std::int32_t kept = 0;
        for (std::size_t d = 0; d < place.size(); ++d) if (place[d] == 0) {
            place[d] = kept;
            databases[static_cast<std::size_t>(kept++)] = databases[d];
        }
        databases.resize(static_cast<std::size_t>(kept));
        for (std::size_t i = 0; i < ticks.size(); ++i) if (ticks[i].database >= 0) ticks[i].database = place[static_cast<std::size_t>(ticks[i].database)];
    }
    void drop_last_frame() {
        const Frame& last = frames[frames.size() - 1];
        placed.drop_back(bones.size());
        if (last.scales) scales.drop_back(bones.size());
        targets.drop_back(last.target_count);
        frames.drop_back(1);
    }
    [[nodiscard]] std::size_t bytes() const noexcept { return ticks.bytes() + frames.bytes() + placed.bytes() + scales.bytes() + targets.bytes(); }
};

struct WorldKept {
    float seconds = kDefaultSeconds;
    std::map<std::uint64_t, Kept> figures;
    std::map<std::uint64_t, float> asked;     // by `watch`: seconds
    std::vector<ecs::Entity> known;           // the animators the last choice was made of
    std::vector<std::pair<std::uint64_t, float>> marked;
    std::optional<Place> shown;
};

class Recorder final : public Watcher {
public:
    bool ticks(const ecs::World& world, std::span<const ecs::Entity> animators, const NameOfEntity& name, bool replay) override {
        std::vector<ecs::Entity> fresh;
        {
            const std::lock_guard lock(mutex);
            const auto it = worlds.find(world.id());
            if (it == worlds.end()) return false;
            WorldKept& k = it->second;
            k.shown.reset();  // time goes on
            for (auto& [id, f] : k.figures) f.rewound = false;
            if (!replay) choose(world, k, animators);
            for (auto& [id, f] : k.figures) if (f.name.empty()) fresh.push_back(f.entity);
        }
        for (const ecs::Entity e : fresh) {
            std::string text = name(e);
            if (text.empty()) text = "entity " + std::to_string(e.id());
            const std::lock_guard lock(mutex);
            if (Kept* f = find(world.id(), e)) f->name = std::move(text);
        }
        return true;
    }
    bool watches(std::uint64_t world, ecs::Entity entity) const override {
        const std::lock_guard lock(mutex);
        return find(world, entity) != nullptr;
    }
    void ticked(std::uint64_t world, const TickSeen& seen) override;
    void drawn(std::uint64_t world, const PoseSeen& seen) override;
    const PastFrame* past(std::uint64_t world, ecs::Entity entity) const override {
        const std::lock_guard lock(mutex);
        const Kept* f = find(world, entity);
        return f != nullptr && f->rewound ? &f->past : nullptr;
    }
    void origin_moved(std::uint64_t world, const scene::OriginWatch& origin) override {
        const std::lock_guard lock(mutex);
        const auto it = worlds.find(world);
        if (it == worlds.end()) return;
        for (auto& [id, f] : it->second.figures) {
            for (std::size_t i = 0; i < f.frames.size(); ++i) origin.map_matrix(f.frames[i].root.m);
            for (std::size_t i = 0; i < f.targets.size(); ++i) f.targets[i].position = origin.map(f.targets[i].position);
        }
    }
    void forget(std::uint64_t world) override {
        const std::lock_guard lock(mutex);
        worlds.erase(world);
        if (worlds.empty()) set_watcher(nullptr);
    }

    [[nodiscard]] Kept* find(std::uint64_t world, ecs::Entity e) { return const_cast<Kept*>(std::as_const(*this).find(world, e)); }
    [[nodiscard]] const Kept* find(std::uint64_t world, ecs::Entity e) const {
        const auto it = worlds.find(world);
        if (it == worlds.end()) return nullptr;
        const auto f = it->second.figures.find(e.id());
        return f != it->second.figures.end() ? &f->second : nullptr;
    }

    mutable std::mutex mutex;
    std::map<std::uint64_t, WorldKept> worlds;

private:
    // The marked figures; without a mark the first ones with an animator, those that search their poses before the others.
    static void choose(const ecs::World& world, WorldKept& k, std::span<const ecs::Entity> animators) {
        std::vector<std::pair<std::uint64_t, float>> marked;
        for (const ecs::Entity e : animators) {
            const auto asked = k.asked.find(e.id());
            const auto* mark = world.get_read<AnimationWatch>(e);
            const float seconds = asked != k.asked.end() ? asked->second : mark != nullptr && mark->enabled ? mark->seconds : 0.0f;
            if (seconds > 0) marked.emplace_back(e.id(), std::min(seconds, kMostSeconds));
        }
        if (marked == k.marked && std::ranges::equal(k.known, animators)) return;
        k.marked = marked;
        k.known.assign(animators.begin(), animators.end());
        const bool any = !marked.empty();
        if (!any) {
            std::vector<ecs::Entity> all(animators.begin(), animators.end());
            std::ranges::sort(all, [&](ecs::Entity a, ecs::Entity b) {
                const bool ma = world.has<MotionMatcher>(a), mb = world.has<MotionMatcher>(b);
                return ma != mb ? ma : a.id() < b.id();
            });
            for (std::size_t i = 0; i < all.size() && i < kUnasked; ++i) marked.emplace_back(all[i].id(), k.seconds);
        }
        std::erase_if(k.figures, [&](const auto& kv) { return std::ranges::none_of(marked, [&](const auto& m) { return m.first == kv.first; }); });
        for (const auto& [id, seconds] : marked) {
            Kept& f = k.figures[id];
            f.entity = ecs::Entity::from_id(id);
            f.seconds = seconds;
            f.marked = any;
        }
    }
};

Recorder& recorder() { static Recorder& r = *new Recorder; return r; }  // outlives every world

template <class T> std::int32_t place_in(std::vector<T>& list, const T& value) {
    const auto it = std::find(list.begin(), list.end(), value);
    if (it != list.end()) return static_cast<std::int32_t>(it - list.begin());
    list.push_back(value);
    return static_cast<std::int32_t>(list.size()) - 1;
}

void Recorder::ticked(std::uint64_t world, const TickSeen& seen) {
    const std::lock_guard lock(mutex);
    Kept* f = find(world, seen.entity);
    if (f == nullptr) return;
    f->tick_seconds = seen.seconds > 0 ? seen.seconds : f->tick_seconds;
    // a client's correction runs ticks again, and a restored state goes on from an earlier one
    while (f->ticks.size() > 0 && f->ticks[f->ticks.size() - 1].step >= seen.step) f->ticks.drop_back(1);
    if (f->definition != seen.definition) {
        if (f->definition != nullptr && !same_places(f->definition->graph, seen.definition->graph)) f->forget_frames();
        f->definition = seen.definition;
        f->rig = nullptr;
    }
    const Tick* before = f->ticks.size() > 0 ? &f->ticks[f->ticks.size() - 1] : nullptr;
    Tick t;
    t.step = seen.step;
    if (seen.matched != nullptr && seen.matcher != nullptr && seen.database != nullptr) {
        const MotionMatchState& m = *seen.matched;
        const MotionMatcher& asked = *seen.matcher;
        const PoseDatabase& db = *seen.database;
        t.matching = true;
        t.database = place_in(f->databases, std::shared_ptr<const PoseDatabase>(seen.database));
        const auto seconds_of = [&](std::int32_t clip, LoopTime at) {
            return clip >= 0 && static_cast<std::size_t>(clip) < db.clip_infos.size() ? static_cast<float>(local_time(at) * static_cast<double>(db.clip_infos[static_cast<std::size_t>(clip)].duration)) : 0.0f;
        };
        t.take = m.clip_index;
        t.time = seconds_of(m.clip_index, m.clip_time);
        t.cost = m.last_cost;
        t.contacts = m.foot_contacts;
        t.searched = seen.search.made;
        t.run_out = seen.search.run_out;
        t.from_take = seen.search.made ? seen.search.clip : m.previous_clip_index;
        t.from_frame = seen.search.frame;
        t.from_time = t.from_frame >= 0 && static_cast<std::size_t>(t.from_frame) < db.frames.size() ? db.frames[static_cast<std::size_t>(t.from_frame)].time : seconds_of(m.previous_clip_index, m.previous_clip_time);
        t.cut = before != nullptr ? m.jump_serial != f->jumps || !before->matching : t.from_take < 0;
        f->jumps = m.jump_serial;
        t.tags = seen.search.made ? seen.search.tags : asked.tag_mask;
        t.playing_tags = seen.search.made ? seen.search.playing_tags : asked.playing_tags;
        t.kind_tags = asked.kind_tags;
        t.kinds_only = asked.kinds_only;
        t.from_start = asked.from_start;
        t.asked_turn = asked.asked_turn;
        t.pose_weight = asked.pose_weight;
        t.trajectory_weight = asked.trajectory_weight;
        t.continuing_bias = asked.continuing_bias;
        t.asked_count = static_cast<std::uint8_t>(std::min<std::size_t>(asked.trajectory.size(), t.asked.size()));
        std::copy_n(asked.trajectory.data(), t.asked_count, t.asked.begin());
        t.path = path_of_frame(db, database_frame_at(db, t.take, t.time));
    }
    else t.cut = before != nullptr && before->matching;
    t.layer_count = static_cast<std::uint8_t>(std::min<std::size_t>(seen.state.layers.size(), kLayers));
    for (std::size_t i = 0; i < t.layer_count; ++i) {
        const AnimatorLayerState& l = seen.state.layers[i];
        t.layers[i] = {l.state, l.next, l.progress, static_cast<float>(normalized(l.time)), layer_on(seen.state, static_cast<int>(i)) ? l.weight : 0.0f};
    }
    if (seen.events != nullptr) for (const AnimationEventRecord& e : seen.events->events) {
        if (t.event_count == kEvents) break;
        t.events[t.event_count++] = {static_cast<std::uint32_t>(place_in(f->event_names, e.name)), e.time};
    }
    if (seen.moves != nullptr) for (const ActiveModifier& a : seen.moves->active) {
        if (t.modifier_count == kModifiers) break;
        t.modifiers[t.modifier_count++] = {static_cast<std::uint32_t>(place_in(f->modifiers, a.modifier.id)), a.now, modifier_share(*seen.moves, a), a.leaving};
    }
    f->ticks.push(t);
    const auto kept = core::saturate_cast<std::uint64_t>(std::ceil(f->seconds / f->tick_seconds));
    while (f->ticks.size() > 0 && f->ticks[0].step + kept <= seen.step) f->ticks.drop(1);
    if (f->databases.size() > f->databases_kept) {  // another one came: those without a tick go
        f->forget_databases();
        f->databases_kept = f->databases.size();
    }
}

// A foot at rest stands flat: the ground under its ankle and under its toes, or as far ahead as the ankle is high for a foot without any.
std::array<Vec3, 2> sole_under(const Pose& rest, std::span<const std::int32_t> parents, int foot, Quat to_model) {
    const Bone& ankle = rest[static_cast<std::size_t>(foot)];
    float ground = 0;
    for (const Bone& b : rest) ground = std::min(ground, b.t.y);
    const Vec3 ahead = qrotate(to_model, {0, 0, ankle.t.y - ground});
    Vec3 ball{ankle.t.x + ahead.x, ground, ankle.t.z + ahead.z};
    for (std::size_t b = 0; b < rest.size(); ++b)
        if (parents[b] == foot && rest[b].t.y < ankle.t.y) { ball = {rest[b].t.x, ground, rest[b].t.z}; break; }
    const Quat back{-ankle.r.x, -ankle.r.y, -ankle.r.z, ankle.r.w};
    const auto own = [&](Vec3 p) {
        const Vec3 v = qrotate(back, {p.x - ankle.t.x, p.y - ankle.t.y, p.z - ankle.t.z});
        const auto by = [](float a, float s) { return s != 0 ? a / s : a; };
        return Vec3{by(v.x, ankle.s.x), by(v.y, ankle.s.y), by(v.z, ankle.s.z)};
    };
    return {own({ankle.t.x, ground, ankle.t.z}), own(ball)};
}

void Recorder::drawn(std::uint64_t world, const PoseSeen& seen) {
    const std::lock_guard lock(mutex);
    Kept* f = find(world, seen.entity);
    if (f == nullptr) return;
    const std::size_t bones = seen.model.size();
    if (f->rig != &seen.skeleton && f->bones != seen.skeleton.names) {
        f->frames.clear();
        f->placed.clear();
        f->scales.clear();
        f->targets.clear();
        f->bones = seen.skeleton.names;
        f->parents = seen.skeleton.parents;
    }
    if (f->rig != &seen.skeleton) seen.skeleton.to_model(seen.skeleton.rest, f->rest);
    f->rig = &seen.skeleton;
    f->feet = seen.feet;
    // of the ticks a correction took back the frames stay as they were seen; a paused world draws one frame again and again
    if (f->frames.size() > 0) {
        const Frame& last = f->frames[f->frames.size() - 1];
        if (last.step == seen.step && last.alpha == seen.alpha) return;
        if (last.step > seen.step) {  // the clock went back
            f->frames.clear();
            f->placed.clear();
            f->scales.clear();
            f->targets.clear();
        } else if (f->frames.size() > 1) {
            // slow motion draws a tick again and again: the last frame stays, the ones close before it go
            const Frame& before = f->frames[f->frames.size() - 2];
            if (before.step == seen.step && last.alpha - before.alpha < kFrameGap) f->drop_last_frame();
        }
    }
    Frame n;
    n.step = seen.step;
    n.alpha = seen.alpha;
    n.root = seen.root;
    n.contacts = seen.contacts;
    n.ground = seen.ground;
    if (bones > 0) n.scale = seen.model[0].s;
    const auto same = [](Vec3 a, Vec3 b) { return std::memcmp(&a, &b, sizeof a) == 0; };
    n.scales = std::ranges::any_of(seen.model, [&](const Bone& b) { return !same(b.s, n.scale); });
    n.first_scale = static_cast<std::uint32_t>(f->scales.gone() + f->scales.size());
    n.first_target = static_cast<std::uint32_t>(f->targets.gone() + f->targets.size());
    n.target_count = static_cast<std::uint32_t>(seen.targets.size());
    for (const Bone& b : seen.model) f->placed.push({b.t, b.r});
    if (n.scales) for (const Bone& b : seen.model) f->scales.push(b.s);
    for (const SolverTarget& t : seen.targets) f->targets.push(t);
    f->frames.push(n);
    const auto kept = core::saturate_cast<std::uint64_t>(std::ceil(f->seconds / f->tick_seconds));
    while (f->frames.size() > 0 && f->frames[0].step + kept <= seen.step) {
        const Frame& old = f->frames[0];
        f->placed.drop(bones);
        if (old.scales) f->scales.drop(bones);
        f->targets.drop(old.target_count);
        f->frames.drop(1);
    }
}

}  // namespace

void start(std::uint64_t world, float seconds) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    r.worlds[world].seconds = std::clamp(seconds, 1.0f, kMostSeconds);
    r.worlds[world].known.clear();
    set_watcher(&r);
}

void stop(std::uint64_t world) { recorder().forget(world); }

bool recording(std::uint64_t world) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    return r.worlds.contains(world);
}

void watch(std::uint64_t world, ecs::Entity entity, float seconds) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    const auto it = r.worlds.find(world);
    if (it == r.worlds.end()) return;
    if (seconds > 0) it->second.asked[entity.id()] = seconds;
    else it->second.asked.erase(entity.id());
}

std::vector<Figure> figures(std::uint64_t world) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    std::vector<Figure> out;
    const auto it = r.worlds.find(world);
    if (it == r.worlds.end()) return out;
    for (const auto& [id, f] : it->second.figures) {
        const float seconds = f.ticks.size() > 0 ? static_cast<float>(f.ticks[f.ticks.size() - 1].step - f.ticks[0].step + 1) * f.tick_seconds : 0.0f;
        out.push_back({f.entity, f.name, seconds, f.ticks.size(), f.frames.size(), f.bytes(), f.marked});
    }
    return out;
}

bool snapshot(std::uint64_t world, ecs::Entity entity, Recording& out, bool poses) {
    out = Recording{};
    Recorder& r = recorder();
    std::unique_lock lock(r.mutex);
    const Kept* f = r.find(world, entity);
    if (f == nullptr) return false;
    out.figure = f->name;
    out.engine = std::string(core::version_string());
    out.tick_seconds = f->tick_seconds;
    out.bones = f->bones;
    out.parents.assign(f->parents.begin(), f->parents.end());
    out.feet = {f->feet[0], f->feet[1]};
    for (const schema::StringId name : f->event_names) out.events.emplace_back(schema::intern_text(name));
    if (f->definition != nullptr) for (const Layer& l : f->definition->graph.layers) {
        LayerNames& names = out.layers.emplace_back();
        names.name = l.name;
        for (const State& s : l.states) names.states.push_back(s.name);
    }
    out.databases = f->databases;
    for (const auto& db : f->databases) {
        out.first_take.push_back(static_cast<std::int32_t>(out.takes.size()));
        for (std::size_t c = 0; c < db->clip_infos.size(); ++c) {
            const PoseDbClipInfo& ci = db->clip_infos[c];
            out.takes.push_back({c < db->clips.size() ? db->clips[c].name : std::string(), ci.duration, ci.loop, ci.tag_mask, static_cast<std::uint32_t>(out.tag_sets.size())});
        }
        out.tag_sets.push_back(db->tags);
    }
    if (!f->databases.empty()) out.to_model = from_path_space(f->databases.back()->has_avatar ? &f->databases.back()->avatar : nullptr);
    for (std::size_t side = 0; side < 2; ++side) if (f->feet[side] >= 0 && static_cast<std::size_t>(f->feet[side]) < f->rest.size()) out.soles[side] = sole_under(f->rest, f->parents, f->feet[side], out.to_model);
    f->ticks.copy(out.ticks);
    for (Tick& t : out.ticks) {
        if (t.database < 0) continue;
        const std::int32_t first = out.first_take[static_cast<std::size_t>(t.database)];
        if (t.take >= 0) t.take += first;
        if (t.from_take >= 0) t.from_take += first;
    }
    f->frames.copy(out.frames);
    for (Frame& frame : out.frames) {
        frame.first_scale -= static_cast<std::uint32_t>(f->scales.gone());
        frame.first_target -= static_cast<std::uint32_t>(f->targets.gone());
    }
    f->targets.copy(out.targets);
    if (poses) {
        f->placed.copy(out.placed);
        f->scales.copy(out.scales);
    }
    const std::vector<std::uint64_t> modifiers = f->modifiers;
    lock.unlock();  // the assets have a lock of their own
    for (const std::uint64_t id : modifiers) {
        const auto asset = modifier_asset(id);
        out.modifiers.push_back(asset != nullptr ? asset->name : std::string());
    }
    return true;
}

void show(std::uint64_t world, std::uint64_t step, float alpha) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    const auto it = r.worlds.find(world);
    if (it == r.worlds.end()) return;
    it->second.shown = Place{step, alpha};
    for (auto& [id, f] : it->second.figures) {
        f.rewound = false;
        // the last frame not after that place, the first one kept before it
        std::size_t lo = 0, hi = f.frames.size();
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            const Frame& m = f.frames[mid];
            if (m.step < step || (m.step == step && m.alpha <= alpha)) lo = mid + 1;
            else hi = mid;
        }
        if (f.frames.size() == 0) continue;
        const std::size_t at = lo > 0 ? lo - 1 : 0;
        const Frame& frame = f.frames[at];
        f.past_model.resize(f.bones.size());
        for (std::size_t b = 0; b < f.bones.size(); ++b) {
            const Placed& p = f.placed[at * f.bones.size() + b];
            f.past_model[b] = {p.t, p.r, frame.scales ? f.scales[frame.first_scale - static_cast<std::uint32_t>(f.scales.gone()) + b] : frame.scale};
        }
        f.past = {frame.root, f.past_model};
        f.rewound = true;
    }
}

void live(std::uint64_t world) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    const auto it = r.worlds.find(world);
    if (it == r.worlds.end()) return;
    it->second.shown.reset();
    for (auto& [id, f] : it->second.figures) f.rewound = false;
}

std::optional<Place> shown(std::uint64_t world) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    const auto it = r.worlds.find(world);
    return it != r.worlds.end() ? it->second.shown : std::nullopt;
}

}  // namespace jage::animation::rewind
