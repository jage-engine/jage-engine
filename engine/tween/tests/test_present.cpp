#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/audio/audio.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/tween/components.hpp"
#include "jage/tween/present.hpp"
#include "jage/tween/stage.hpp"

namespace tw = jage::tween;
namespace e = jage::ecs;
namespace r = jage::renderer;
namespace a = jage::audio;

JAGE_TEST(present, property_block_material_and_audio_writers_drive_targets) {
    JAGE_CHECK(tw::present_available());
    e::World w;
    tw::Stage& stage = tw::Stage::of(w);

    // 1. PropertyBlock float & color
    r::PropertyBlock block;
    block.set_float("_Tint", 0.0f);
    block.set_color("_BaseColor", jage::schema::Color{0, 0, 0, 1});
    tw::present::bind_property_block(500, &block);

    // 2. RuntimeMaterial float & color
    r::RuntimeMaterial mat("Lit");
    JAGE_CHECK(mat.set_float("_Smoothness", 0.1f));
    JAGE_CHECK(mat.set_color("_BaseColor", jage::schema::Color{0, 0, 0, 1}));
    tw::present::bind_material(600, &mat);

    // 3. Audio Engine bus & parameter (offline backend)
    a::Engine audio;
    a::EngineDesc desc;
    desc.device = "offline";
    std::string err;
    JAGE_CHECK(audio.start(desc, err));
    a::BusDesc bd;
    bd.id = "sfx";
    bd.volume = 1.0f;
    const a::BusId bus = audio.define_bus(bd);
    a::ParameterDesc pd;
    pd.name = "tension";
    pd.min = 0.0f;
    pd.max = 1.0f;
    pd.value = 0.0f;
    const a::ParamId pid = audio.define_parameter(pd);
    JAGE_CHECK(pid != a::kNoParameter);
    tw::present::bind_audio(&audio);

    tw::StageSpec ss;
    ss.spec.duration = 0.2;
    ss.spec.ease = tw::Ease::Linear;

    const tw::Handle h_bf = stage.start_property_block(500, tw::PropertyKind::Float, "_Tint", tw::value(0), tw::value(1.0), false, ss);
    const tw::Handle h_bc = stage.start_property_block(500, tw::PropertyKind::Color, "_BaseColor", tw::value(0), tw::value(1.0, 0.5, 0.25, 1.0), false, ss);
    const tw::Handle h_mf = stage.start_material(600, tw::PropertyKind::Float, "_Smoothness", tw::value(0), tw::value(0.9), false, ss);
    const tw::Handle h_mc = stage.start_material(600, tw::PropertyKind::Color, "_BaseColor", tw::value(0), tw::value(0.2, 0.4, 0.8, 1.0), false, ss);
    const tw::Handle h_ab = stage.start_audio_bus(bus, 0.0f, 0.25f, false, ss);
    const tw::Handle h_ap = stage.start_audio_parameter("tension", 0.0f, 0.75f, false, ss);
    JAGE_CHECK(h_bf.valid() && h_bc.valid() && h_mf.valid() && h_mc.valid() && h_ab.valid() && h_ap.valid());

    // Step midpoint (100 ms)
    (void)stage.step(tw::Point::Frame, 100'000'000, 100'000'000);
    float smooth = 0;
    JAGE_CHECK(mat.get_float("_Smoothness", smooth));
    JAGE_CHECK(std::fabs(smooth - 0.5f) < 1e-3f);
    JAGE_CHECK(std::fabs(audio.parameter(pid) - 0.375f) < 1e-3f);

    // Step to completion (another 100 ms)
    (void)stage.step(tw::Point::Frame, 100'000'000, 100'000'000);
    JAGE_CHECK(mat.get_float("_Smoothness", smooth) && std::fabs(smooth - 0.9f) < 1e-3f);
    jage::schema::Color mc{};
    JAGE_CHECK(mat.get_color("_BaseColor", mc) && std::fabs(mc.r - 0.2f) < 1e-3f && std::fabs(mc.b - 0.8f) < 1e-3f);
    const auto it_f = block.values().find("_Tint");
    JAGE_CHECK(it_f != block.values().end() && std::fabs(std::get<float>(it_f->second) - 1.0f) < 1e-3f);
    const auto it_c = block.values().find("_BaseColor");
    JAGE_CHECK(it_c != block.values().end() && std::fabs(std::get<jage::schema::Color>(it_c->second).g - 0.5f) < 1e-3f);
    JAGE_CHECK(std::fabs(audio.buses()[bus].volume - 0.25f) < 1e-3f);
    JAGE_CHECK(std::fabs(audio.parameter(pid) - 0.75f) < 1e-3f);

    // Unbind kills active rows targeting the unbound block/material
    const tw::Handle h_kill = stage.start_property_block(500, tw::PropertyKind::Float, "_Tint", tw::value(0), tw::value(2.0), true, ss);
    JAGE_CHECK(stage.alive(h_kill));
    tw::present::unbind_property_block(stage, 500);
    JAGE_CHECK(!stage.alive(h_kill));

    tw::present::unbind_material(stage, 600);
    tw::present::bind_audio(nullptr);
    audio.stop();
}

JAGE_TEST(present, second_tween_on_same_property_kills_previous_even_at_lower_row_index) {
    e::World w;
    tw::Stage& stage = tw::Stage::of(w);

    r::PropertyBlock block;
    block.set_float("_Tint", 0.0f);
    tw::present::bind_property_block(700, &block);

    tw::StageSpec ss;
    ss.spec.duration = 0.4;
    ss.spec.ease = tw::Ease::Linear;

    // Occupy row 0 with a dummy, row 1 with fade-in, then free row 0 so fade-out takes lower row index 0.
    const tw::Handle dummy = stage.start_float(tw::Writer::None, 0, 0.0f, 1.0f, ss);
    const tw::Handle fade_in = stage.start_property_block(700, tw::PropertyKind::Float, "_Tint", tw::value(0.0), tw::value(1.0), true, ss);
    JAGE_CHECK(dummy.valid() && fade_in.valid());
    JAGE_CHECK(stage.control(dummy, tw::Control::Kill));

    (void)stage.step(tw::Point::Frame, 100'000'000, 100'000'000);
    const float after_in = std::get<float>(block.values().at("_Tint"));
    JAGE_CHECK(std::fabs(after_in - 0.25f) < 1e-3f);

    tw::StageSpec ss_out;
    ss_out.spec.duration = 0.2;
    ss_out.spec.ease = tw::Ease::Linear;
    const tw::Handle fade_out = stage.start_property_block(700, tw::PropertyKind::Float, "_Tint", tw::value(0.0), tw::value(0.0), false, ss_out);
    JAGE_CHECK(fade_out.valid());
    JAGE_CHECK(!stage.alive(fade_in));
    int killed_events = 0;
    for (const tw::StageEvent& ev : stage.events())
        if (ev.serial == fade_in.serial && ev.kind == tw::TweenEventKind::Killed) ++killed_events;
    JAGE_CHECK(killed_events == 1);

    (void)stage.step(tw::Point::Frame, 100'000'000, 100'000'000);
    const float mid_out = std::get<float>(block.values().at("_Tint"));
    JAGE_CHECK(std::fabs(mid_out - 0.125f) < 1e-3f);

    tw::present::unbind_property_block(stage, 700);
}

JAGE_TEST(present, world_hash_is_invariant_across_all_non_field_writers_and_detects_entity_field) {
    JAGE_CHECK(tw::present_available());
    const JageApi& api = jage::scripting::api();
    JAGE_CHECK(api.renderer_property_block_begin != nullptr && api.renderer_property_block_set != nullptr);

    e::World w_plain;
    jage::sim::Simulation s_plain(w_plain, 30);
    e::World w_staged;
    jage::sim::Simulation s_staged(w_staged, 30);

    const e::TypeId types[] = {e::type_id<jage::scene::Transform>(), e::type_id<tw::TweenProbeValue>()};
    std::vector<e::Entity> ents_plain;
    std::vector<e::Entity> ents_staged;
    ents_plain.reserve(32);
    ents_staged.reserve(32);
    const float zero_f = 0.0f;
    const float zero_c[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    for (int i = 0; i < 32; ++i) {
        const e::Entity ep = w_plain.create(types);
        const e::Entity es = w_staged.create(types);
        w_plain.get<tw::TweenProbeValue>(ep)->value = static_cast<float>(i);
        w_staged.get<tw::TweenProbeValue>(es)->value = static_cast<float>(i);
        JAGE_CHECK(api.renderer_property_block_begin(jage::scripting::handle(w_plain), ep.id(), 0) != 0);
        JAGE_CHECK(api.renderer_property_block_set(jage::scripting::handle(w_plain), ep.id(), 0, "_Tint", 5, &zero_f, 0) != 0);
        JAGE_CHECK(api.renderer_property_block_set(jage::scripting::handle(w_plain), ep.id(), 1, "_BaseColor", 10, zero_c, 0) != 0);
        JAGE_CHECK(api.renderer_property_block_begin(jage::scripting::handle(w_staged), es.id(), 0) != 0);
        JAGE_CHECK(api.renderer_property_block_set(jage::scripting::handle(w_staged), es.id(), 0, "_Tint", 5, &zero_f, 0) != 0);
        JAGE_CHECK(api.renderer_property_block_set(jage::scripting::handle(w_staged), es.id(), 1, "_BaseColor", 10, zero_c, 0) != 0);
        // Align the process-monotonic MaterialOverride.block id before baseline so both twin worlds start hash-equal.
        w_plain.get<r::MaterialOverride>(ep)->block = w_staged.get_read<r::MaterialOverride>(es)->block;
        ents_plain.push_back(ep);
        ents_staged.push_back(es);
    }
    JAGE_CHECK(e::world_hash(w_plain) == e::world_hash(w_staged));

    r::RuntimeMaterial mat("Lit");
    JAGE_CHECK(mat.set_float("_Smoothness", 0.1f));
    JAGE_CHECK(mat.set_color("_BaseColor", jage::schema::Color{0, 0, 0, 1}));
    tw::present::bind_material(601, &mat);

    a::Engine audio;
    a::EngineDesc desc;
    desc.device = "offline";
    std::string err;
    JAGE_CHECK(audio.start(desc, err));
    a::BusDesc bd;
    bd.id = "m7_sfx";
    bd.volume = 1.0f;
    const a::BusId bus = audio.define_bus(bd);
    a::ParameterDesc pd;
    pd.name = "m7_tension";
    pd.min = 0.0f;
    pd.max = 1.0f;
    pd.value = 0.0f;
    const a::ParamId pid = audio.define_parameter(pd);
    JAGE_CHECK(pid != a::kNoParameter);
    tw::present::bind_audio(&audio);

    tw::Stage& stage = tw::Stage::of(w_staged);
    for (std::size_t i = 0; i < 32; ++i) {
        tw::StageSpec ss;
        ss.spec.duration = 0.5;
        ss.spec.ease = tw::Ease::OutQuad;
        ss.spec.loops = -1;
        ss.spec.loop = tw::Loop::Yoyo;
        ss.point = (i & 1u) != 0 ? tw::Point::Late : tw::Point::Frame;
        ss.unscaled = (i & 2u) != 0;
        JAGE_CHECK(stage.start_property_block(ents_staged[i].id(), tw::PropertyKind::Float, "_Tint", tw::value(0.0), tw::value(1.0), false, ss).valid());
        JAGE_CHECK(stage.start_property_block(ents_staged[i].id(), tw::PropertyKind::Color, "_BaseColor", tw::value(0.0), tw::value(1.0, 0.5, 0.25, 1.0), false, ss).valid());
    }
    tw::StageSpec ss_frame;
    ss_frame.spec.duration = 0.4;
    ss_frame.spec.ease = tw::Ease::Linear;
    ss_frame.spec.loops = -1;
    ss_frame.spec.loop = tw::Loop::Yoyo;
    ss_frame.point = tw::Point::Frame;

    tw::StageSpec ss_late = ss_frame;
    ss_late.point = tw::Point::Late;
    ss_late.unscaled = true;

    JAGE_CHECK(stage.start_material(601, tw::PropertyKind::Float, "_Smoothness", tw::value(0.0), tw::value(0.9), false, ss_frame).valid());
    JAGE_CHECK(stage.start_material(601, tw::PropertyKind::Color, "_BaseColor", tw::value(0.0), tw::value(0.2, 0.4, 0.8, 1.0), false, ss_late).valid());
    JAGE_CHECK(stage.start_audio_bus(bus, 0.0f, 0.25f, false, ss_frame).valid());
    JAGE_CHECK(stage.start_audio_parameter("m7_tension", 0.0f, 0.9f, false, ss_late).valid());
    JAGE_CHECK(stage.start_float(tw::Writer::ManagedSetter, 901, 0.0f, 50.0f, ss_frame).valid());
    JAGE_CHECK(stage.start_float(tw::Writer::ManagedSetter, 902, 0.0f, 50.0f, ss_late).valid());
    JAGE_CHECK(stage.start_float(tw::Writer::None, 903, 0.0f, 10.0f, ss_frame).valid());
    JAGE_CHECK(stage.start_float(tw::Writer::None, 904, 0.0f, 10.0f, ss_late).valid());

    for (int f = 0; f < 60; ++f) {
        (void)s_plain.frame(16'666'667);
        (void)s_staged.frame(16'666'667);
        JAGE_CHECK(e::world_hash(w_plain) == e::world_hash(w_staged));
    }

    // Confirm presentation targets actually changed while world hash remained invariant.
    float smooth = 0.0f;
    JAGE_CHECK(mat.get_float("_Smoothness", smooth) && std::fabs(smooth - 0.1f) > 1e-2f);
    JAGE_CHECK(audio.parameter(pid) > 1e-2f);
    JAGE_CHECK(stage.frame_writes() == 0);

    // Adding one EntityField frame row must mutate the ECS world and break world-hash equality.
    tw::StageSpec ss_field;
    ss_field.spec.duration = 0.2;
    ss_field.spec.ease = tw::Ease::Linear;
    ss_field.point = tw::Point::Frame;
    JAGE_CHECK(stage.start_field(ents_staged[0], tw::bind(&tw::TweenProbeValue::value), tw::value(99.0), ss_field).valid());
    (void)s_plain.frame(16'666'667);
    (void)s_staged.frame(16'666'667);
    JAGE_CHECK(stage.frame_writes() >= 1);
    JAGE_CHECK(e::world_hash(w_plain) != e::world_hash(w_staged));

    tw::present::unbind_material(stage, 601);
    for (std::size_t i = 0; i < 32; ++i) {
        (void)api.renderer_property_block_begin(jage::scripting::handle(w_plain), ents_plain[i].id(), 1);
        (void)api.renderer_property_block_begin(jage::scripting::handle(w_staged), ents_staged[i].id(), 1);
    }
    tw::present::bind_audio(nullptr);
    audio.stop();
}
