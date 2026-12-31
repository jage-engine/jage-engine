#include <cmath>
#include <string>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/run.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/tween/stage.hpp"

namespace tw = jage::tween;
namespace e = jage::ecs;
namespace sim = jage::sim;

namespace {

struct DiagCounter {
    int errors = 0;
    int warnings = 0;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.subsystem != "tween") return;
        auto* self = static_cast<DiagCounter*>(user);
        if (d.severity == jage::core::Severity::Error) ++self->errors;
        else if (d.severity == jage::core::Severity::Warning) ++self->warnings;
    }
    DiagCounter() { jage::core::set_diagnostic_sink(&sink, this); }
    ~DiagCounter() { jage::core::set_diagnostic_sink(nullptr, nullptr); }
};

}  // namespace

JAGE_TEST(stage, world_hash_is_unchanged_by_stage_tweens) {
    e::World w_plain;
    sim::Simulation s_plain(w_plain, 30);
    e::World w_staged;
    sim::Simulation s_staged(w_staged, 30);
    const e::TypeId types[] = {e::type_id<jage::scene::Transform>()};
    for (int i = 0; i < 32; ++i) {
        (void)w_plain.create(types);
        (void)w_staged.create(types);
    }
    JAGE_CHECK(e::world_hash(w_plain) == e::world_hash(w_staged));

    tw::Stage& stage = tw::Stage::of(w_staged);
    tw::StageSpec ss;
    ss.spec.duration = 0.5;
    ss.spec.ease = tw::Ease::OutQuad;
    ss.spec.loops = -1;
    for (int i = 0; i < 2000; ++i)
        JAGE_CHECK(stage.start_float(tw::Writer::None, static_cast<std::uint64_t>(i + 1), 0.0f, 100.0f, ss).valid());
    JAGE_CHECK(stage.active_count() == 2000);
    const std::uint64_t before_step = e::world_hash(w_staged);
    (void)stage.step(tw::Point::Frame, 16'666'667, 16'666'667);
    JAGE_CHECK(e::world_hash(w_staged) == before_step);

    for (int f = 0; f < 5; ++f) {
        (void)s_plain.frame(16'666'667);
        (void)s_staged.frame(16'666'667);
    }
    JAGE_CHECK(e::world_hash(w_plain) == e::world_hash(w_staged));
}

JAGE_TEST(stage, frame_and_late_points_scaled_and_unscaled_and_kill_target) {
    e::World w;
    sim::Simulation s(w, 30);
    tw::Stage& stage = tw::Stage::of(w);

    tw::StageSpec s_frame;
    s_frame.spec.duration = 0.2;
    s_frame.spec.ease = tw::Ease::Linear;
    s_frame.point = tw::Point::Frame;

    tw::StageSpec s_late = s_frame;
    s_late.point = tw::Point::Late;

    tw::StageSpec s_unscaled = s_frame;
    s_unscaled.unscaled = true;

    const tw::Handle hf = stage.start_float(tw::Writer::ManagedSetter, 101, 0.0f, 10.0f, s_frame);
    const tw::Handle hl = stage.start_float(tw::Writer::ManagedSetter, 102, 0.0f, 20.0f, s_late);
    const tw::Handle hu = stage.start_float(tw::Writer::ManagedSetter, 101, 0.0f, 100.0f, s_unscaled);
    JAGE_CHECK(hf.valid() && hl.valid() && hu.valid());

    // Pause simulation -> scaled_ns = 0, unscaled_ns = 100 ms: only unscaled advances
    (void)stage.step(tw::Point::Frame, 0, 100'000'000);
    JAGE_CHECK(stage.managed_values().size() == 1);
    JAGE_CHECK(stage.managed_values()[0].serial == hu.serial);
    JAGE_CHECK(std::fabs(stage.managed_values()[0].v[0] - 50.0) < 1e-3);

    // Late point advances only hl
    (void)stage.step(tw::Point::Late, 100'000'000, 100'000'000);
    JAGE_CHECK(stage.managed_values().size() == 1);
    JAGE_CHECK(stage.managed_values()[0].serial == hl.serial);
    JAGE_CHECK(std::fabs(stage.managed_values()[0].v[0] - 10.0) < 1e-3);

    // Kill by target 101 kills both hf and hu, leaving hl alive
    JAGE_CHECK(stage.kill_target(101) == 2);
    JAGE_CHECK(!stage.alive(hf) && !stage.alive(hu) && stage.alive(hl));
}

JAGE_TEST(stage, frame_writes_are_counted_and_refused_under_recorder) {
    e::World w;
    sim::Simulation s(w, 30);
    const e::TypeId types[] = {e::type_id<tw::TweenProbeValue>()};
    const e::Entity ent = w.create(types);
    w.get<tw::TweenProbeValue>(ent)->value = 0.0f;

    tw::Stage& stage = tw::Stage::of(w);
    const tw::FieldBinding fb = tw::bind(&tw::TweenProbeValue::value);
    tw::StageSpec ss;
    ss.spec.duration = 0.2;
    ss.spec.ease = tw::Ease::Linear;

    const tw::Handle h = stage.start_field(ent, fb, tw::value(40.0), ss);
    JAGE_CHECK(h.valid());
    (void)stage.step(tw::Point::Frame, 100'000'000, 100'000'000);
    JAGE_CHECK(std::fabs(w.get_read<tw::TweenProbeValue>(ent)->value - 20.0f) < 1e-3f);
    JAGE_CHECK(stage.frame_writes() == 1);

    // Starting a recorder refuses new and in-flight frame writes with Error diagnostics (decision D2)
    sim::RecordOptions ro;
    std::string err;
    auto rec = sim::Recorder::start(s, nullptr, ro, err);
    JAGE_CHECK(rec != nullptr && s.recording());
    JAGE_CHECK(stage.frame_writes_refused());

    DiagCounter diags;
    const tw::Handle h2 = stage.start_field(ent, fb, tw::value(80.0), ss);
    JAGE_CHECK(!h2.valid());
    JAGE_CHECK(diags.errors == 1);

    // Existing frame-write row is refused and killed on step without modifying value or frame_writes
    const std::uint64_t before_writes = stage.frame_writes();
    (void)stage.step(tw::Point::Frame, 100'000'000, 100'000'000);
    JAGE_CHECK(stage.frame_writes() == before_writes);
    JAGE_CHECK(std::fabs(w.get_read<tw::TweenProbeValue>(ent)->value - 20.0f) < 1e-3f);
    JAGE_CHECK(!stage.alive(h));
    JAGE_CHECK(diags.errors == 2);
}

JAGE_TEST(stage, server_profile_without_present_twin_warns_and_refuses_presentation_targets) {
    // jage_tween_tests links jage_tween alone without jage_tween_present (server profile configuration)
    JAGE_CHECK(!tw::present_available());
    e::World w;
    tw::Stage& stage = tw::Stage::of(w);
    tw::StageSpec ss;
    ss.spec.duration = 0.2;
    DiagCounter diags;
    JAGE_CHECK(!stage.start_property_block(1, tw::PropertyKind::Float, "_Tint", tw::value(0), tw::value(1), true, ss).valid());
    JAGE_CHECK(!stage.start_material(1, tw::PropertyKind::Float, "_Smoothness", tw::value(0), tw::value(1), true, ss).valid());
    JAGE_CHECK(!stage.start_audio_bus(0, 1.0f, 0.5f, true, ss).valid());
    JAGE_CHECK(!stage.start_audio_parameter("tension", 0.0f, 1.0f, true, ss).valid());
    JAGE_CHECK(diags.warnings == 4);
}

JAGE_TEST(stage, zero_native_allocations_after_warm_up) {
    tw::Stage stage;
    tw::StageSpec ss;
    ss.spec.duration = 0.1;
    ss.spec.ease = tw::Ease::OutQuad;
    // Warm up pools, serial table, target index and event buffers
    for (int wave = 0; wave < 4; ++wave) {
        for (int i = 0; i < 200; ++i)
            (void)stage.start_float(tw::Writer::ManagedSetter, static_cast<std::uint64_t>(i + 1), 0.0f, 10.0f, ss);
        (void)stage.step(tw::Point::Frame, 50'000'000, 50'000'000, false);
        (void)stage.step(tw::Point::Frame, 50'000'000, 50'000'000, false);
    }
    jage::test_alloc::start();
    for (int wave = 0; wave < 20; ++wave) {
        for (int i = 0; i < 200; ++i)
            (void)stage.start_float(tw::Writer::ManagedSetter, static_cast<std::uint64_t>(i + 1), 0.0f, 10.0f, ss);
        (void)stage.step(tw::Point::Frame, 50'000'000, 50'000'000, false);
        (void)stage.step(tw::Point::Frame, 50'000'000, 50'000'000, false);
    }
    const auto allocs = jage::test_alloc::stop();
    if (jage::test_alloc::counts()) JAGE_CHECK(allocs.thread_count == 0);
}

JAGE_TEST(stage, entity_filter_does_not_kill_material_or_bus_with_same_numeric_id) {
    e::World w;
    tw::Stage& stage = tw::Stage::of(w);
    const e::TypeId types[] = {e::type_id<tw::TweenProbeValue>()};
    const e::Entity ent = w.create(types);
    w.get<tw::TweenProbeValue>(ent)->value = 0.0f;

    tw::StageSpec ss;
    ss.spec.duration = 1.0;
    ss.spec.ease = tw::Ease::Linear;

    const tw::Handle h_field = stage.start_field(ent, tw::bind(&tw::TweenProbeValue::value), tw::value(10.0), ss);
    const tw::Handle h_other = stage.start_float(tw::Writer::ManagedSetter, ent.id(), 0.0f, 10.0f, ss);
    JAGE_CHECK(h_field.valid() && h_other.valid());

    // Entity filter kills only Entity-domain rows (EntityField / PropertyBlock), not Other/Material/Audio rows sharing the id.
    JAGE_CHECK(stage.control_all(tw::Filter{tw::Filter::By::Entity, ent.id()}, tw::Control::Kill) == 1);
    JAGE_CHECK(!stage.alive(h_field));
    JAGE_CHECK(stage.alive(h_other));

    // kill_target(id) kills across all target domains.
    JAGE_CHECK(stage.kill_target(ent.id()) == 1);
    JAGE_CHECK(!stage.alive(h_other));
}

JAGE_TEST(stage, from_flag_writes_start_value_immediately) {
    e::World w;
    tw::Stage& stage = tw::Stage::of(w);
    const e::TypeId types[] = {e::type_id<tw::TweenProbeValue>()};
    const e::Entity ent = w.create(types);
    w.get<tw::TweenProbeValue>(ent)->value = 5.0f;

    tw::StageSpec ss;
    ss.spec.duration = 0.4;
    ss.spec.ease = tw::Ease::Linear;
    ss.spec.from = true;

    const tw::Handle h = stage.start_field(ent, tw::bind(&tw::TweenProbeValue::value), tw::value(25.0), ss);
    JAGE_CHECK(h.valid());
    // From swaps from/to and immediately writes the starting value (25.0) before any step.
    JAGE_CHECK(std::fabs(w.get_read<tw::TweenProbeValue>(ent)->value - 25.0f) < 1e-3f);
    (void)stage.step(tw::Point::Frame, 200'000'000, 200'000'000);
    JAGE_CHECK(std::fabs(w.get_read<tw::TweenProbeValue>(ent)->value - 15.0f) < 1e-3f);
}

JAGE_TEST(stage, cross_world_stage_handle_is_refused) {
    e::World w1;
    e::World w2;
    tw::Stage& st1 = tw::Stage::of(w1);
    tw::Stage& st2 = tw::Stage::of(w2);
    tw::StageSpec ss;
    ss.spec.duration = 1.0;
    const tw::Handle h1 = st1.start_float(tw::Writer::None, 1, 0.0f, 10.0f, ss);
    JAGE_CHECK(h1.valid() && st1.alive(h1));
    DiagCounter diags;
    JAGE_CHECK(!st2.alive(h1));
    JAGE_CHECK(!st2.control(h1, tw::Control::Kill));
    JAGE_CHECK(diags.errors >= 1);
    JAGE_CHECK(st1.alive(h1));
}
