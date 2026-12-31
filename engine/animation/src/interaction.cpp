#include "jage/animation/interaction.hpp"

#include <algorithm>

namespace jage::animation {
namespace {

float eased(float share) noexcept { const float u = std::clamp(share, 0.0f, 1.0f); return u * u * (3 - 2 * u); }

void record(AnimationEvents* events, schema::StringId name, const Interaction& x, float seconds) {
    if (events == nullptr || name.empty()) return;
    AnimationEventRecord r;
    r.name = name;
    r.int_value = static_cast<std::int32_t>(x.slot);
    r.time = seconds;
    r.weight = x.weight;
    events->events.push_back(r);
}

Interaction* held(ecs::World& w, ecs::Entity character, IkSlot slot) {
    if (!w.alive(character)) return nullptr;
    auto* all = w.get<Interactions>(character);
    if (all == nullptr) return nullptr;
    for (Interaction& x : all->active) if (x.slot == slot && !x.stopped && x.phase != InteractionPhase::Release) return &x;
    return nullptr;
}

}  // namespace

bool start_interaction(ecs::World& w, ecs::Entity character, ecs::Entity target, std::optional<IkSlot> slot, bool interrupt) {
    if (!w.alive(character) || !w.alive(target)) return false;
    const auto* grip = w.get_read<InteractionTarget>(target);
    if (grip == nullptr) return false;
    Interaction next;
    next.target.id = target.id();
    next.slot = slot.value_or(grip->slot);
    if (Interaction* busy = held(w, character, next.slot); busy != nullptr) {
        if (!interrupt) return false;
        busy->stopped = true;
        busy->paused = false;
    }
    if (!w.has<Interactions>(character)) (void)w.add(character, ecs::type_id<Interactions>());
    w.get<Interactions>(character)->active.push_back(next);
    return true;
}

bool stop_interaction(ecs::World& w, ecs::Entity character, IkSlot slot) {
    Interaction* x = held(w, character, slot);
    if (x == nullptr) return false;
    x->stopped = true;
    x->paused = false;
    return true;
}

bool pause_interaction(ecs::World& w, ecs::Entity character, IkSlot slot, bool paused) {
    Interaction* x = held(w, character, slot);
    if (x != nullptr) x->paused = paused;
    return x != nullptr;
}

void step_interactions(ecs::World& w, ecs::Entity character, double dt) {
    const auto* before = w.get_read<Interactions>(character);
    if (before == nullptr || before->active.empty()) return;
    auto& active = w.get<Interactions>(character)->active;
    const auto* animator = w.get_read<Animator>(character);
    AnimationEvents* events = animator != nullptr && !animator->fire_events ? nullptr : w.get<AnimationEvents>(character);
    const double step = std::max(0.0, dt), early = step * 0.01;  // whole ticks add up a hair short
    std::size_t kept = 0;
    for (std::size_t i = 0; i < active.size(); ++i) {
        Interaction x = active[i];
        x.previous_weight = x.weight;
        const ecs::Entity target = ecs::Entity::from_id(x.target.id);
        const auto* grip = w.alive(target) ? w.get_read<InteractionTarget>(target) : nullptr;
        const InteractionTarget at = grip != nullptr ? *grip : InteractionTarget{};
        if (grip != nullptr) x.release = grip->release;
        const auto let_go = [&] {
            x.phase = InteractionPhase::Release;
            x.paused = false;
            x.time = 0;
            x.from = x.weight;
            record(events, at.on_release, x, 0);
        };
        if (x.phase != InteractionPhase::Release && (x.stopped || grip == nullptr)) let_go();
        if (!x.paused) {
            x.time += step;
            const double reach = static_cast<double>(at.reach), hold = static_cast<double>(at.hold), release = static_cast<double>(x.release);
            if (x.phase == InteractionPhase::Reach) {
                x.weight = reach > 0 ? eased(static_cast<float>(x.time / reach)) : 1.0f;
                if (x.time >= reach - early) {
                    x.phase = InteractionPhase::Hold;
                    x.time = std::max(0.0, x.time - reach);
                    x.weight = 1;
                    record(events, at.on_touch, x, at.reach);
                }
            } else if (x.phase == InteractionPhase::Hold) {
                if (hold <= 0) x.time = 0;
                else if (x.time >= hold - early) let_go();
            } else {
                x.weight = release > 0 ? x.from * (1 - eased(static_cast<float>(x.time / release))) : 0.0f;
                if (x.time >= release - early) x.weight = 0;
            }
        }
        // the frames after the last tick still blend from its weight, so an entry leaves one tick after it reached zero
        if (x.phase == InteractionPhase::Release && x.weight <= 0 && x.previous_weight <= 0) continue;
        active[kept++] = x;
    }
    active.resize(kept);
}

}  // namespace jage::animation
