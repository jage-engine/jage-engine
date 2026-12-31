// The determinism scenario `tween-mix`: every lane, ease, loop mode, control and lifetime path, started and steered between steps.
#include <memory>
#include <vector>

#include "internal.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"

JAGE_SYSTEM("tween-jobs.starts", "tween") {
    s.internal();
    s.reads<jage::scene::Transform, jage::tween::TweenProbeValue>().doc("tween-jobs scenario: starts, pauses, seeks and kills tweens of other rows from a chunk job");
}

namespace jage::tween::detail {
namespace {

class MixRun final : public ecs::ScenarioRun {
public:
    MixRun(ecs::World& w, std::uint64_t seed, std::size_t n) : state_(w, 30), systems_(phase_systems(state_)), seed_(seed) {
        for (std::size_t i = 0; i < n; ++i) entities_.push_back(spawn(w, i));
        for (std::size_t i = 0; i < n; i += 3) start(w, i, 0);
    }
    void before_step(ecs::World& w, std::uint64_t step) override {
        const std::size_t n = entities_.size();
        for (std::size_t i = 0; i < n; ++i) if ((i * 7 + step) % 53 == 0) start(w, i, step);
        if (step % 40 == 0) { Filter f; f.by = Filter::By::Tag; f.value = step % 4; (void)control_all(w, f, Control::Pause); }
        if (step % 40 == 20) { Filter f; f.by = Filter::By::Tag; f.value = (step - 20) % 4; (void)control_all(w, f, Control::Resume); }
        if (step % 97 == 0) (void)set_group_time_scale(w, 1, 0.5 + static_cast<double>(step % 5) * 0.25);
        if (step % 61 == 0) { Filter f; f.by = Filter::By::Group; f.value = 2; (void)control_all(w, f, Control::Kill); }
        if (step % 89 == 0 && n != 0) {
            const std::size_t i = static_cast<std::size_t>(step % n);
            Filter f;
            f.by = Filter::By::Entity;
            f.value = entities_[i].id();
            (void)control_all(w, f, step % 2 == 0 ? Control::Complete : Control::Rewind);
        }
        if (step % 150 == 0 && n != 0) {
            const std::size_t i = static_cast<std::size_t>((step / 150) % n);
            w.destroy(entities_[i]);
            entities_[i] = spawn(w, i);
        }
        if (step == 300) (void)set_keep_steps(w, 16);
    }
    std::span<ecs::SystemDesc> systems() override { return systems_; }

private:
    static ecs::Entity spawn(ecs::World& w, std::size_t i) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<TweenProbeValue>()};
        const ecs::Entity e = w.create(types);
        w.get<scene::Transform>(e)->position = {static_cast<float>(i % 41), 0, static_cast<float>(i % 13)};
        return e;
    }
    void start(ecs::World& w, std::size_t i, std::uint64_t step) {
        auto rng = core::Rng::stream(seed_, "tween-mix", i, step);
        Spec s;
        s.ease = static_cast<Ease>(rng.below(kEaseCount));
        s.loop = static_cast<Loop>(rng.below(3));
        s.loops = rng.below(4) == 0 ? -1 : static_cast<std::int32_t>(1 + rng.below(3));
        s.duration = rng.below(20) == 0 && s.loops != -1 ? 0.0 : 0.1 + rng.uniform() * 1.5;
        s.delay = rng.chance(0.2) ? rng.uniform() * 0.5 : 0.0;
        s.relative = rng.chance(0.3);
        s.from = rng.chance(0.1);
        s.snap = rng.chance(0.1);
        s.tag = static_cast<std::uint32_t>(rng.below(4));
        s.group = static_cast<std::uint16_t>(rng.below(3));
        s.time_scale = 0.5 + rng.uniform();
        const ecs::Entity e = entities_[i];
        const auto x = static_cast<float>(rng.uniform(-10, 10)), y = static_cast<float>(rng.uniform(-10, 10));
        switch (rng.below(7)) {
            case 0: (void)move(w, e, {x, y, 1}, s); break;
            case 1: (void)rotate(w, e, detail::euler_quat(static_cast<double>(x) * 17.0, static_cast<double>(y) * 9.0, 30.0), s); break;
            case 2: (void)rotate_euler(w, e, {x * 40.0f, y * 90.0f, 0}, s); break;
            case 3: (void)scale(w, e, {1 + x * 0.1f, 1, 1 - y * 0.05f}, s); break;
            case 4: (void)field(w, e, bind(&TweenProbeValue::value), value(static_cast<double>(x)), s); break;
            case 5: (void)field(w, e, bind(&TweenProbeValue::tint), value(0.5, static_cast<double>(y) * 0.05, 0.25, 1), s); break;
            default: {
                const Handle h = move(w, e, {y, x, 0}, s);
                const bool seek = rng.chance(0.5);
                const double argument = rng.uniform() * 0.8;
                (void)control(w, h, seek ? Control::Seek : Control::TimeScale, argument);
                break;
            }
        }
    }
    State state_;
    std::vector<ecs::SystemDesc> systems_;
    std::vector<ecs::Entity> entities_;
    std::uint64_t seed_ = 1;
};

// Every row of a chunk job may start or control a tween on another row's entity, so two chunks often name one track in a step.
class JobsRun final : public ecs::ScenarioRun {
public:
    JobsRun(ecs::World& w, std::uint64_t seed, std::size_t n) : state_(w, 30), systems_(phase_systems(state_)), seed_(seed) {
        for (std::size_t i = 0; i < n; ++i) {
            const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<TweenProbeValue>()};
            const ecs::Entity e = w.create(types);
            w.get<scene::Transform>(e)->position = {static_cast<float>(i % 23), 0, 0};
            entities_.push_back(e);
        }
        ecs::QueryDesc d;
        d.all = {ecs::type_id<scene::Transform>(), ecs::type_id<TweenProbeValue>()};
        query_ = std::make_unique<ecs::Query>(w, d);
        systems_.push_back(ecs::system_desc("tween-jobs.starts", query_.get(), &kernel, this));
    }
    void before_step(ecs::World&, std::uint64_t) override {}
    std::span<ecs::SystemDesc> systems() override { return systems_; }

private:
    static void kernel(ecs::World& w, ecs::ChunkView& v, void* user) {
        const auto& run = *static_cast<const JobsRun*>(user);
        ecs::CommandBuffer& cmd = w.commands();
        const std::uint32_t tick = w.tick();
        const std::size_t n = run.entities_.size();
        const auto ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const std::uint64_t i = ents[r].index;
            if ((i * 7 + tick) % 11 != 0 || n == 0) continue;
            auto rng = core::Rng::stream(run.seed_, "tween-jobs", i, tick);
            const ecs::Entity target = run.entities_[static_cast<std::size_t>((i * 13 + tick) % n)];
            Spec s;
            s.ease = static_cast<Ease>(rng.below(kEaseCount));
            s.loop = static_cast<Loop>(rng.below(3));
            s.loops = static_cast<std::int32_t>(1 + rng.below(3));
            s.duration = 0.1 + rng.uniform();
            s.tag = static_cast<std::uint32_t>(rng.below(3));
            s.relative = rng.chance(0.3);
            const auto x = static_cast<float>(rng.uniform(-8, 8));
            switch (rng.below(6)) {
                case 0: (void)move(cmd, w, target, {x, 1, -x}, s); break;
                case 1: (void)rotate_euler(cmd, w, target, {0, x * 45.0f, 0}, s); break;
                case 2: (void)scale(cmd, w, target, {1 + x * 0.05f, 1, 1}, s); break;
                case 3: {
                    const Handle h = field(cmd, w, target, bind(&TweenProbeValue::value), value(static_cast<double>(x)), s);
                    if (rng.chance(0.5)) control(cmd, h, Control::Pause);
                    break;
                }
                case 4: {
                    const Handle h = move(cmd, w, target, {0, x, 0}, s);
                    control(cmd, h, rng.chance(0.5) ? Control::Kill : Control::Seek, 0.05);
                    break;
                }
                default: {
                    Filter f;
                    f.by = Filter::By::Tag;
                    f.value = rng.below(3);
                    control_all(cmd, f, rng.chance(0.5) ? Control::Pause : Control::Resume);
                    break;
                }
            }
        }
    }
    State state_;
    std::vector<ecs::SystemDesc> systems_;
    std::vector<ecs::Entity> entities_;
    std::unique_ptr<ecs::Query> query_;
    std::uint64_t seed_ = 1;
};

// Queued starts (all five StartOps), pre-drain controls and playback-drained starts: deterministic across worker counts.
class QueueRun final : public ecs::ScenarioRun {
public:
    QueueRun(ecs::World& w, std::uint64_t seed, std::size_t n) : state_(w, 30), systems_(phase_systems(state_)), seed_(seed) {
        for (std::size_t i = 0; i < n; ++i) entities_.push_back(spawn(w, i));
        for (std::size_t i = 0; i < n; i += 3) start(w, i, 0, i % 9 == 0);
    }
    void before_step(ecs::World& w, std::uint64_t step) override {
        const std::size_t n = entities_.size();
        Handle pre_drain{};
        std::size_t started = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if ((i * 7 + step) % 53 != 0) continue;
            const bool queued = started % 3 == 0;
            const Handle h = start(w, i, step, queued);
            if (queued && !pre_drain.valid() && h.valid()) pre_drain = h;
            ++started;
        }
        // control one queued handle before the drain (drains what was queued so far)
        if (pre_drain.valid()) (void)control(w, pre_drain, step % 2 == 0 ? Control::Pause : Control::Seek, 0.15);
        // leave one queued start undrained for the step's playback hook to drain
        if (n != 0) (void)start(w, static_cast<std::size_t>(step % n), step + 1000, true);
        if (step % 40 == 0) { Filter f; f.by = Filter::By::Tag; f.value = step % 4; (void)control_all(w, f, Control::Pause); }
        if (step % 40 == 20) { Filter f; f.by = Filter::By::Tag; f.value = (step - 20) % 4; (void)control_all(w, f, Control::Resume); }
    }
    std::span<ecs::SystemDesc> systems() override { return systems_; }

private:
    static ecs::Entity spawn(ecs::World& w, std::size_t i) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<TweenProbeValue>()};
        const ecs::Entity e = w.create(types);
        w.get<scene::Transform>(e)->position = {static_cast<float>(i % 41), 0, static_cast<float>(i % 13)};
        return e;
    }
    Handle start(ecs::World& w, std::size_t i, std::uint64_t step, bool queued) {
        auto rng = core::Rng::stream(seed_, "tween-queue-sc", i, step);
        Spec s;
        s.ease = static_cast<Ease>(rng.below(kEaseCount));
        s.loop = static_cast<Loop>(rng.below(3));
        s.loops = rng.below(4) == 0 ? -1 : static_cast<std::int32_t>(1 + rng.below(3));
        s.duration = 0.1 + rng.uniform() * 1.5;
        s.delay = rng.chance(0.2) ? rng.uniform() * 0.5 : 0.0;
        s.relative = rng.chance(0.3);
        s.from = rng.chance(0.1);
        s.snap = rng.chance(0.1);
        s.tag = static_cast<std::uint32_t>(rng.below(4));
        s.group = static_cast<std::uint16_t>(rng.below(3));
        s.time_scale = 0.5 + rng.uniform();
        const ecs::Entity e = entities_[i];
        const auto x = static_cast<float>(rng.uniform(-10, 10)), y = static_cast<float>(rng.uniform(-10, 10));
        const std::uint64_t op = rng.below(5);
        const auto d = [](float v) { return static_cast<double>(v); };
        if (queued) {
            StartRecord rec;
            rec.entity = e;
            rec.spec = s;
            switch (op) {
                case 0: rec.op = StartOp::Move; rec.to = value(d(x), d(y), 1.0); break;
                case 1: rec.op = StartOp::Scale; rec.to = value(1.0 + d(x) * 0.1, 1.0, 1.0 - d(y) * 0.05); break;
                case 2: {
                    const schema::Quat q = detail::euler_quat(d(x) * 17.0, d(y) * 9.0, 30.0);
                    rec.op = StartOp::Rotate;
                    rec.to = value(d(q.x), d(q.y), d(q.z), d(q.w));
                    break;
                }
                case 3: rec.op = StartOp::RotateEuler; rec.to = value(d(x) * 40.0, d(y) * 90.0, 0.0); break;
                default:
                    rec.op = StartOp::Field;
                    rec.binding = bind(&TweenProbeValue::value);
                    rec.to = value(d(x));
                    break;
            }
            return enqueue(w, rec);
        }
        switch (op) {
            case 0: return move(w, e, {x, y, 1}, s);
            case 1: return scale(w, e, {1 + x * 0.1f, 1, 1 - y * 0.05f}, s);
            case 2: return rotate(w, e, detail::euler_quat(static_cast<double>(x) * 17.0, static_cast<double>(y) * 9.0, 30.0), s);
            case 3: return rotate_euler(w, e, {x * 40.0f, y * 90.0f, 0}, s);
            default: return field(w, e, bind(&TweenProbeValue::value), value(static_cast<double>(x)), s);
        }
    }
    State state_;
    std::vector<ecs::SystemDesc> systems_;
    std::vector<ecs::Entity> entities_;
    std::uint64_t seed_ = 1;
};

// Every R4 channel capability: axis mask composition, world space under moving parents, FromTo, retarget, loop delay and end delay.
class ChannelsRun final : public ecs::ScenarioRun {
public:
    ChannelsRun(ecs::World& w, std::uint64_t seed, std::size_t n) : state_(w, 30), systems_(phase_systems(state_)), seed_(seed) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<TweenProbeValue>()};
        for (std::size_t i = 0; i < n; ++i) {
            const ecs::Entity e = w.create(types);
            w.get<scene::Transform>(e)->position = {static_cast<float>(i % 29), static_cast<float>((i * 3) % 17), static_cast<float>(i % 7)};
            entities_.push_back(e);
            handles_.push_back({});
        }
        // Build 3-level parent chains for the first half so world-space tracks resolve under moving parents and grandparents.
        for (std::size_t i = 1; i < n / 2; ++i) {
            const std::size_t p = (i % 3 == 0) ? 0 : i - 1;
            if (p != i && !ecs::is_descendant(w, entities_[p], entities_[i])) (void)ecs::set_parent(w, entities_[i], entities_[p]);
        }
        for (std::size_t i = 0; i < n; i += 2) start(w, i, 0);
    }
    void before_step(ecs::World& w, std::uint64_t step) override {
        const std::size_t n = entities_.size();
        for (std::size_t i = 0; i < n; ++i) {
            if ((i * 11 + step) % 47 == 0) start(w, i, step);
            else if ((i * 13 + step) % 37 == 0 && handles_[i].valid() && alive(w, handles_[i])) {
                auto rng = core::Rng::stream(seed_, "tween-chan-ret", i, step);
                const bool restart = rng.chance(0.4);
                const float x = static_cast<float>(rng.uniform(-12, 12)), y = static_cast<float>(rng.uniform(-12, 12)), z = static_cast<float>(rng.uniform(-6, 6));
                if (handles_[i].lane == Lane::Field) (void)retarget(w, handles_[i], value(static_cast<double>(x)), restart);
                else (void)retarget(w, handles_[i], schema::Vec3{x, y, z}, restart);
            }
        }
        if (step % 45 == 0) { Filter f; f.by = Filter::By::Tag; f.value = 1; (void)control_all(w, f, Control::Pause); }
        if (step % 45 == 10) { Filter f; f.by = Filter::By::Tag; f.value = 1; (void)control_all(w, f, Control::Resume); }
    }
    std::span<ecs::SystemDesc> systems() override { return systems_; }

private:
    void start(ecs::World& w, std::size_t i, std::uint64_t step) {
        auto rng = core::Rng::stream(seed_, "tween-channels", i, step);
        Spec s;
        s.ease = static_cast<Ease>(rng.below(kEaseCount));
        s.loop = static_cast<Loop>(rng.below(3));
        s.loops = rng.below(5) == 0 ? -1 : static_cast<std::int32_t>(1 + rng.below(3));
        s.duration = 0.2 + rng.uniform() * 0.8;
        s.delay = rng.chance(0.2) ? 0.1 : 0.0;
        s.loop_delay = rng.chance(0.35) ? 0.1 : 0.0;
        s.end_delay = (s.loops > 0 && rng.chance(0.35)) ? 0.1 : 0.0;
        s.tag = static_cast<std::uint32_t>(rng.below(3));
        s.watched = rng.chance(0.25);
        const ecs::Entity e = entities_[i];
        const float x = static_cast<float>(rng.uniform(-10, 10)), y = static_cast<float>(rng.uniform(-10, 10)), z = static_cast<float>(rng.uniform(-5, 5));
        switch (rng.below(7)) {
            case 0: {
                // Concurrent disjoint X and Y moves on one entity.
                (void)move_x(w, e, x, s);
                Spec sy = s;
                sy.duration = 0.25 + rng.uniform() * 0.6;
                handles_[i] = move_y(w, e, y, sy);
                break;
            }
            case 1: {
                // World-space move (including under moving parents).
                s.space = Space::World;
                s.axis_mask = rng.chance(0.5) ? kAxisXYZ : kAxisXY;
                handles_[i] = move(w, e, {x, y, z}, s);
                break;
            }
            case 2: {
                // Explicit FromTo move.
                handles_[i] = move_from_to(w, e, {x * 0.5f, -y * 0.5f, z}, {x, y, -z}, s);
                break;
            }
            case 3: {
                // Disjoint scale X and Z.
                (void)scale_x(w, e, 1.0f + std::fabs(x) * 0.1f, s);
                handles_[i] = scale_z(w, e, 1.0f + std::fabs(z) * 0.1f, s);
                break;
            }
            case 4: {
                // Partial-axis Euler rotation + world-space rotation.
                s.axis_mask = rng.chance(0.5) ? kAxisY : kAxisXYZ;
                s.space = rng.chance(0.4) ? Space::World : Space::Local;
                handles_[i] = rotate_euler(w, e, {x * 15.0f, y * 30.0f, z * 10.0f}, s);
                break;
            }
            case 5: {
                // Field FromTo with delays.
                handles_[i] = field_from_to(w, e, bind(&TweenProbeValue::value), value(static_cast<double>(z)), value(static_cast<double>(x)), s);
                break;
            }
            default: {
                // World-space FromTo scale.
                s.space = Space::World;
                handles_[i] = scale_from_to(w, e, {1, 1, 1}, {1.2f, 1.3f, 1.1f}, s);
                break;
            }
        }
    }
    State state_;
    std::vector<ecs::SystemDesc> systems_;
    std::vector<ecs::Entity> entities_;
    std::vector<Handle> handles_;
    std::uint64_t seed_ = 1;
};

std::unique_ptr<ecs::ScenarioRun> create_mix(ecs::World& w, std::uint64_t seed, std::size_t entities) {
    return std::make_unique<MixRun>(w, seed, entities);
}
std::unique_ptr<ecs::ScenarioRun> create_jobs(ecs::World& w, std::uint64_t seed, std::size_t entities) {
    return std::make_unique<JobsRun>(w, seed, entities);
}
std::unique_ptr<ecs::ScenarioRun> create_queue(ecs::World& w, std::uint64_t seed, std::size_t entities) {
    return std::make_unique<QueueRun>(w, seed, entities);
}
std::unique_ptr<ecs::ScenarioRun> create_channels(ecs::World& w, std::uint64_t seed, std::size_t entities) {
    return std::make_unique<ChannelsRun>(w, seed, entities);
}

const ecs::ScenarioRegistration g_mix{ecs::Scenario{"tween-mix", "tweens on every lane with every ease, loop mode, control and lifetime path at 30 Hz", &create_mix}};
const ecs::ScenarioRegistration g_jobs{ecs::Scenario{"tween-jobs", "tweens started, paused, sought and killed from chunk jobs, two chunks often on one track", &create_jobs}};
const ecs::ScenarioRegistration g_queue{ecs::Scenario{"tween-queue", "queued starts across all five StartOps, pre-drain controls and playback-drained starts at 30 Hz", &create_queue}};
const ecs::ScenarioRegistration g_channels{ecs::Scenario{"tween-channels", "axis masks, world space under moving parents, FromTo, retarget, loop delay and end delay at 30 Hz", &create_channels}};

}  // namespace
}  // namespace jage::tween::detail
