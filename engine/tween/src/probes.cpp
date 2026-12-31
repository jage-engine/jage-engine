// Test-scene probes of the tween package: the pinned ease bits, lanes landing exactly on their targets, equal hashes on any workers.
#include <cmath>

#include "internal.hpp"
#include "pinned.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/run.hpp"
#include "jage/tween/stage.hpp"

namespace jage::tween::detail {
namespace {

bool eases_pinned() {
    if (ease_table_digest() != kPinnedTableDigest) return false;
    for (std::uint16_t i = 0; i < kEaseCount; ++i)
        if (evaluation_digest(static_cast<Ease>(i), kPinnedSamples) != kPinnedEvaluationDigests[i]) return false;
    return true;
}

bool lanes_land() {
    ecs::World w;
    sim::Simulation s(w, 30);
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<TweenProbeValue>()};
    const ecs::Entity e = w.create(types);
    Spec spec;
    spec.duration = 1;
    spec.ease = Ease::OutBounce;
    const Handle p = move(w, e, {1, 2, 3}, spec);
    const Handle r = rotate_euler(w, e, {0, 450, 0}, spec);
    const Handle k = scale(w, e, {2, 3, 4}, spec);
    FieldBinding b;
    std::string error;
    if (!bind_field("TweenProbeValue.tint.g", b, error)) return false;
    const Handle f = field(w, e, b, value(0.25), spec);
    if (!p.valid() || !r.valid() || !k.valid() || !f.valid()) return false;
    s.run(30);
    const scene::Transform& t = *w.get_read<scene::Transform>(e);
    const schema::Quat q = euler_quat(0, 450, 0);
    return t.position.x == 1 && t.position.y == 2 && t.position.z == 3 && t.scale.x == 2 && t.scale.z == 4 && t.rotation.y == q.y && t.rotation.w == q.w &&
           w.get_read<TweenProbeValue>(e)->tint.g == 0.25f && !alive(w, p) && !alive(w, f);
}

bool workers_agree() {
    const ecs::Scenario* sc = ecs::find_scenario("tween-mix");
    if (sc == nullptr) return false;
    ecs::ScenarioOptions o;
    o.entities = 300;
    o.steps = 120;
    o.workers = 1;
    o.execution = ecs::PhaseExecution::Inline;
    const std::vector<std::uint64_t> a = ecs::run_scenario(*sc, o);
    o.workers = 4;
    o.execution = ecs::PhaseExecution::Parallel;
    const std::vector<std::uint64_t> b = ecs::run_scenario(*sc, o);
    return !a.empty() && a == b;
}

bool frame_writes_flagged() {
    ecs::World w;
    sim::Simulation s(w, 30);
    const ecs::TypeId types[] = {ecs::type_id<TweenProbeValue>()};
    const ecs::Entity e = w.create(types);
    Stage& stage = Stage::of(w);
    StageSpec ss;
    ss.spec.duration = 0.2;
    ss.spec.ease = Ease::Linear;
    const FieldBinding fb = bind(&TweenProbeValue::value);
    const Handle h1 = stage.start_field(e, fb, value(10.0), ss);
    if (!h1.valid()) return false;
    (void)stage.step(Point::Frame, 100'000'000, 100'000'000);
    if (stage.frame_writes() == 0) return false;
    (void)stage.control(h1, Control::Kill);

    // Under a recorder, frame writes on entity fields must be refused with an invalid handle (decision D2)
    sim::RecordOptions ro;
    std::string err;
    auto rec = sim::Recorder::start(s, nullptr, ro, err);
    if (rec == nullptr) return false;
    const Handle h2 = stage.start_field(e, fb, value(20.0), ss);
    if (h2.valid()) return false;
    return true;
}

bool stage_hash_invariant() {
    ecs::World w_plain;
    sim::Simulation s_plain(w_plain, 30);
    ecs::World w_staged;
    sim::Simulation s_staged(w_staged, 30);
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>()};
    for (int i = 0; i < 64; ++i) {
        (void)w_plain.create(types);
        (void)w_staged.create(types);
    }
    Stage& stage = Stage::of(w_staged);
    StageSpec ss;
    ss.spec.duration = 1.0;
    ss.spec.loops = -1;
    for (int i = 0; i < 1000; ++i) (void)stage.start_float(Writer::None, static_cast<std::uint64_t>(i + 1), 0.0f, 100.0f, ss);
    for (int f = 0; f < 5; ++f) {
        (void)s_plain.frame(16'666'667);
        (void)s_staged.frame(16'666'667);
    }
    return ecs::world_hash(w_plain) == ecs::world_hash(w_staged) && stage.active_count() == 1000;
}

}  // namespace
}  // namespace jage::tween::detail

JAGE_TEST_SCENE_PROBE("eases-pinned", "tween", &jage::tween::detail::eases_pinned);
JAGE_TEST_SCENE_PROBE("lanes-land-exactly", "tween", &jage::tween::detail::lanes_land);
JAGE_TEST_SCENE_PROBE("determinism-workers", "tween", &jage::tween::detail::workers_agree);
JAGE_TEST_SCENE_PROBE("frame-writes-flagged", "tween", &jage::tween::detail::frame_writes_flagged);
JAGE_TEST_SCENE_PROBE("stage-hash-invariant", "tween", &jage::tween::detail::stage_hash_invariant);
