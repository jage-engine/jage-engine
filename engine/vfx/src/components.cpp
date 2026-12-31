#include "jage/vfx/components.hpp"

#include "jage/ecs/ecs.hpp"
#include "jage/sim/sim.hpp"
#include "jage/vfx/vfx.hpp"

using ParticleCurveMode = jage::vfx::ParticleCurveMode;
using ParticleGradientMode = jage::vfx::ParticleGradientMode;
using ParticleSpace = jage::vfx::ParticleSpace;
using ParticleScaling = jage::vfx::ParticleScaling;
using ParticleRenderMode = jage::vfx::ParticleRenderMode;
using ParticlePath = jage::vfx::ParticlePath;
using ParticleCulling = jage::vfx::ParticleCulling;
using ParticleStopAction = jage::vfx::ParticleStopAction;
using ParticleStopState = jage::vfx::ParticleStopState;
using ParticleShapeKind = jage::vfx::ParticleShapeKind;
using ParticleArcMode = jage::vfx::ParticleArcMode;
using ParticleMeshPlacement = jage::vfx::ParticleMeshPlacement;
using ParticleInheritMode = jage::vfx::ParticleInheritMode;
using ParticleCollisionKind = jage::vfx::ParticleCollisionKind;
using ParticleSubEmitterType = jage::vfx::ParticleSubEmitterType;
using ParticleDecalLook = jage::vfx::ParticleDecalLook;
using ParticleSheetAnimation = jage::vfx::ParticleSheetAnimation;
using ParticleSheetRowMode = jage::vfx::ParticleSheetRowMode;
using ParticleSheetTimeMode = jage::vfx::ParticleSheetTimeMode;
using ParticleTrailMode = jage::vfx::ParticleTrailMode;
using ParticleTrailTexture = jage::vfx::ParticleTrailTexture;
using ParticleSort = jage::vfx::ParticleSort;
using ParticleAlignment = jage::vfx::ParticleAlignment;
using ParticleSprite = jage::vfx::ParticleSprite;
using ParticleBlend = jage::vfx::ParticleBlend;
JAGE_ENUM(ParticleCurveMode, {"Constant", 0}, {"Curve", 1}, {"TwoCurves", 2}, {"TwoConstants", 3});
JAGE_ENUM(ParticleGradientMode, {"Color", 0}, {"Gradient", 1}, {"TwoColors", 2}, {"TwoGradients", 3}, {"RandomColor", 4});
JAGE_ENUM(ParticleSpace, {"Local", 0}, {"World", 1}, {"Custom", 2});
JAGE_ENUM(ParticleScaling, {"Hierarchy", 0}, {"Local", 1}, {"Shape", 2});
JAGE_ENUM(ParticleRenderMode, {"Billboard", 0}, {"Stretch", 1}, {"HorizontalBillboard", 2}, {"VerticalBillboard", 3}, {"Mesh", 4}, {"None", 5});
JAGE_ENUM(ParticlePath, {"Auto", 0}, {"Cpu", 1}, {"Gpu", 2});
JAGE_ENUM(ParticleCulling, {"Automatic", 0}, {"PauseAndCatchup", 1}, {"Pause", 2}, {"AlwaysSimulate", 3});
JAGE_ENUM(ParticleStopAction, {"None", 0}, {"Disable", 1}, {"Destroy", 2}, {"Callback", 3});
JAGE_ENUM(ParticleStopState, {"None", 0}, {"Running", 1}, {"Paused", 2}, {"Fired", 3});
JAGE_ENUM(ParticleShapeKind, {"Sphere", 0}, {"Hemisphere", 2}, {"Cone", 4}, {"Box", 5}, {"Mesh", 6}, {"ConeVolume", 8}, {"Circle", 10}, {"Edge", 12}, {"BoxShell", 15}, {"BoxEdge", 16}, {"Donut", 17}, {"Rectangle", 18});
JAGE_ENUM(ParticleArcMode, {"Random", 0}, {"Loop", 1}, {"PingPong", 2}, {"BurstSpread", 3});
JAGE_ENUM(ParticleMeshPlacement, {"Vertex", 0}, {"Edge", 1}, {"Triangle", 2});
JAGE_ENUM(ParticleInheritMode, {"Initial", 0}, {"Current", 1});
JAGE_ENUM(ParticleCollisionKind, {"Planes", 0}, {"World", 1});
JAGE_ENUM(ParticleSubEmitterType, {"Birth", 0}, {"Collision", 1}, {"Death", 2}, {"Trigger", 3}, {"Manual", 4});
JAGE_ENUM(ParticleDecalLook, {"Scorch", 0}, {"Wet", 1}, {"Ripple", 2});
JAGE_ENUM(ParticleSheetAnimation, {"WholeSheet", 0}, {"SingleRow", 1});
JAGE_ENUM(ParticleSheetRowMode, {"Custom", 0}, {"Random", 1}, {"MeshIndex", 2});
JAGE_ENUM(ParticleSheetTimeMode, {"Lifetime", 0}, {"Speed", 1}, {"Fps", 2});
JAGE_ENUM(ParticleTrailMode, {"PerParticle", 0}, {"Ribbon", 1});
JAGE_ENUM(ParticleTrailTexture, {"Stretch", 0}, {"Tile", 1}, {"DistributePerSegment", 2}, {"RepeatPerSegment", 3});
JAGE_ENUM(ParticleSort, {"None", 0}, {"ByDistance", 1}, {"OldestInFront", 2}, {"YoungestInFront", 3}, {"ByDepth", 4});
JAGE_ENUM(ParticleAlignment, {"View", 0}, {"World", 1}, {"Local", 2}, {"Facing", 3}, {"Velocity", 4});
JAGE_ENUM(ParticleSprite, {"Disc", 0}, {"Streak", 1}, {"Puff", 2}, {"Droplet", 3}, {"Ring", 4});
JAGE_ENUM(ParticleBlend, {"Alpha", 0}, {"Additive", 1});

using ParticleCurve = jage::vfx::ParticleCurve;
using ParticleAlphaKey = jage::vfx::ParticleAlphaKey;
using ParticleGradientKeys = jage::vfx::ParticleGradientKeys;
using ParticleGradient = jage::vfx::ParticleGradient;
using ParticleBurst = jage::vfx::ParticleBurst;
using ParticleEmitter = jage::vfx::ParticleEmitter;
using ParticleShape = jage::vfx::ParticleShape;
using ParticleVelocity = jage::vfx::ParticleVelocity;
using ParticleLimitVelocity = jage::vfx::ParticleLimitVelocity;
using ParticleInheritVelocity = jage::vfx::ParticleInheritVelocity;
using ParticleForce = jage::vfx::ParticleForce;
using ParticleColorOverLifetime = jage::vfx::ParticleColorOverLifetime;
using ParticleColorBySpeed = jage::vfx::ParticleColorBySpeed;
using ParticleSizeOverLifetime = jage::vfx::ParticleSizeOverLifetime;
using ParticleSizeBySpeed = jage::vfx::ParticleSizeBySpeed;
using ParticleRotationOverLifetime = jage::vfx::ParticleRotationOverLifetime;
using ParticleRotationBySpeed = jage::vfx::ParticleRotationBySpeed;
using ParticleNoise = jage::vfx::ParticleNoise;
using ParticleCollision = jage::vfx::ParticleCollision;
using ParticleCollisionDecal = jage::vfx::ParticleCollisionDecal;
using ParticleSubEmitter = jage::vfx::ParticleSubEmitter;
using ParticleSubEmitters = jage::vfx::ParticleSubEmitters;
using ParticleTextureSheet = jage::vfx::ParticleTextureSheet;
using ParticleTrails = jage::vfx::ParticleTrails;
using ParticleRenderer = jage::vfx::ParticleRenderer;
using ParticleLod = jage::vfx::ParticleLod;
using Particle = jage::vfx::Particle;
using ParticleData = jage::vfx::ParticleData;
using ParticleState = jage::vfx::ParticleState;
using TrailPoint = jage::vfx::TrailPoint;
using ParticleTrailData = jage::vfx::ParticleTrailData;
using TrailRenderer = jage::vfx::TrailRenderer;
using ParticleEffect = jage::vfx::ParticleEffect;
using ParticleStop = jage::vfx::ParticleStop;
using TrailStop = jage::vfx::TrailStop;
using ParticleGraphOverride = jage::vfx::ParticleGraphOverride;
using ParticleGraphCurveOverride = jage::vfx::ParticleGraphCurveOverride;
using ParticleGraphGradientOverride = jage::vfx::ParticleGraphGradientOverride;
using ParticleGraphCurves = jage::vfx::ParticleGraphCurves;
using ParticleGraph = jage::vfx::ParticleGraph;
using ParticleGraphSystem = jage::vfx::ParticleGraphSystem;
using ParticleGraphState = jage::vfx::ParticleGraphState;

JAGE_STRUCT_IMPL(ParticleCurve, 1) {
    b.widget(jage::schema::WidgetKind::Curve);
    b.doc("a particle value: a constant, a curve over the normalised time, or a random pick between two");
    JAGE_FIELD(mode); JAGE_FIELD(count).range(0, 6).doc("keys of the curve"); JAGE_FIELD(count_min).range(0, 6).doc("keys of the lower curve (TwoCurves)");
    JAGE_FIELD(constant).doc("Constant; TwoConstants: the upper value"); JAGE_FIELD(constant_min).doc("TwoConstants: the lower value");
    JAGE_FIELD(multiplier).doc("scales the curves"); JAGE_FIELD(keys); JAGE_FIELD(keys_min);
}
JAGE_STRUCT_IMPL(ParticleAlphaKey, 1) { JAGE_FIELD(time).range(0, 1); JAGE_FIELD(alpha).range(0, 1); }
JAGE_STRUCT_IMPL(ParticleGradientKeys, 1) {
    JAGE_FIELD(color_count).range(0, 8); JAGE_FIELD(alpha_count).range(0, 8); JAGE_FIELD(stepped).doc("steps instead of blends");
    JAGE_FIELD(colors).doc("sRGB keys in particle modules, linear RGB keys in graph overrides"); JAGE_FIELD(alphas).doc("linear alpha keys");
}
JAGE_STRUCT_IMPL(ParticleGradient, 1) {
    b.widget(jage::schema::WidgetKind::Gradient);
    b.doc("an sRGB particle colour or gradient, or a random pick between two. Alpha is linear");
    JAGE_FIELD(mode);
    JAGE_FIELD(color).doc("sRGB colour with linear alpha, the upper colour in TwoColors");
    JAGE_FIELD(color_min).doc("lower sRGB colour with linear alpha in TwoColors");
    JAGE_FIELD(gradient).doc("sRGB gradient with linear alpha, the upper gradient in TwoGradients");
    JAGE_FIELD(gradient_min).doc("lower sRGB gradient with linear alpha in TwoGradients");
}
JAGE_STRUCT_IMPL(ParticleBurst, 1) { JAGE_FIELD(time).range(0, 100000); JAGE_FIELD(count_min).range(0, 1000000); JAGE_FIELD(count_max).range(0, 1000000); JAGE_FIELD(cycles).doc("0: repeat while emitting"); JAGE_FIELD(interval).range(0.0001, 100000); JAGE_FIELD(probability).range(0, 1); }
JAGE_SCHEMA_IMPL(ParticleEmitter, 2, true) {
    b.doc("a particle system: its main and emission settings");
    JAGE_FIELD(playing).doc("emitting and simulating"); JAGE_FIELD(play_on_awake); JAGE_FIELD(loop); JAGE_FIELD(prewarm).doc("a looping system starts as if it had run one duration");
    JAGE_FIELD(duration).range(0.05, 100000); JAGE_FIELD(start_delay).range(0, 100000); JAGE_FIELD(start_delay_max).range(0, 100000);
    JAGE_FIELD(start_lifetime); JAGE_FIELD(start_speed); JAGE_FIELD(start_size_3d); JAGE_FIELD(start_size); JAGE_FIELD(start_size_y); JAGE_FIELD(start_size_z);
    JAGE_FIELD(start_rotation_3d); JAGE_FIELD(start_rotation).doc("radians; z, the billboard roll"); JAGE_FIELD(start_rotation_x); JAGE_FIELD(start_rotation_y);
    JAGE_FIELD(flip_rotation).range(0, 1); JAGE_FIELD(start_color).doc("sRGB colour or gradient at birth, with linear alpha");
    JAGE_FIELD(gravity_modifier).doc("the share of the world gravity the particles fall with");
    JAGE_FIELD(simulation_speed).range(0, 100); JAGE_FIELD(simulation_space).doc("Local: particles move with the entity; World: they stay where they were emitted; Custom: with custom_space");
    JAGE_FIELD(custom_space); JAGE_FIELD(scaling_mode); JAGE_FIELD(use_unscaled_time); JAGE_FIELD(max_particles).range(0, 1000000);
    JAGE_FIELD(seed).doc("the random seed when auto_random_seed is off"); JAGE_FIELD(auto_random_seed).doc("a seed from the entity and the play count");
    JAGE_FIELD(culling).doc("what an emitter out of view does"); JAGE_FIELD(stop_action);
    JAGE_FIELD(path).doc("Auto selects the GPU at or above the profile threshold when supported and in budget. Emit returns the number placed this frame on either path. Living particles keep drawing on the GPU until a switch to the CPU completes.");
    JAGE_FIELD(emission_enabled); JAGE_FIELD(emission_rate).doc("particles per second over the duration"); JAGE_FIELD(emission_rate_distance).doc("particles per metre moved"); JAGE_FIELD(bursts);
}
// version 2: a value is a constant, a curve or a random pick; the version 1 data surface had plain floats and the over-lifetime modules inline
JAGE_MIGRATION(ParticleEmitter, 1)(jage::core::json::Value& v) {
    using jage::core::json::Value;
    for (const char* k : {"start_lifetime", "start_speed", "start_size", "gravity_modifier", "emission_rate"}) {
        const Value* old = v.find(k);
        if (old == nullptr || !old->is_number()) continue;
        Value c{jage::core::json::Object{}};
        c.set("mode", Value(std::string("Constant")));
        c.set("constant", *old);
        v.set(k, c);
    }
    if (const Value* old = v.find("start_color"); old != nullptr && old->type() == jage::core::json::Type::Array) {
        Value g{jage::core::json::Object{}};
        g.set("mode", Value(std::string("Color")));
        g.set("color", *old);
        v.set("start_color", g);
    }
    for (const char* k : {"shape_enabled", "size_over_lifetime", "size_multiplier", "size_curve", "color_over_lifetime", "color_keys", "alpha_keys", "material", "render_mode", "max_particle_size"}) v.erase(k);
}
JAGE_SCHEMA_IMPL(ParticleShape, 1, true) {
    b.doc("where particles start and which way they fly");
    JAGE_FIELD(enabled); JAGE_FIELD(kind); JAGE_FIELD(radius).range(0, 100000); JAGE_FIELD(radius_thickness).range(0, 1).doc("0: the surface, 1: the whole volume");
    JAGE_FIELD(angle).range(0, 90).doc("cone half angle, degrees"); JAGE_FIELD(length).range(0, 100000); JAGE_FIELD(arc).range(0, 360);
    JAGE_FIELD(arc_mode); JAGE_FIELD(arc_spread).range(0, 1); JAGE_FIELD(arc_speed); JAGE_FIELD(donut_radius).range(0, 100000); JAGE_FIELD(box_thickness);
    JAGE_FIELD(position); JAGE_FIELD(rotation).doc("degrees"); JAGE_FIELD(scale); JAGE_FIELD(align_to_direction);
    JAGE_FIELD(randomize_direction).range(0, 1); JAGE_FIELD(spherize_direction).range(0, 1); JAGE_FIELD(randomize_position).range(0, 100000);
    JAGE_FIELD(mesh).doc("Mesh: the mesh particles start on (its vertices, edges or triangles)"); JAGE_FIELD(placement); JAGE_FIELD(normal_offset).doc("Mesh: the start point moved along the surface normal"); JAGE_FIELD(model_frame).doc("Mesh: a model's mesh in its file's frame, turned half about y as its renderers are");
}
JAGE_SCHEMA_IMPL(ParticleVelocity, 1, true) {
    b.doc("velocity over lifetime: linear, orbital and radial");
    JAGE_FIELD(enabled); JAGE_FIELD(world_space); JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(orbital_x); JAGE_FIELD(orbital_y); JAGE_FIELD(orbital_z);
    JAGE_FIELD(orbital_offset); JAGE_FIELD(radial); JAGE_FIELD(speed_modifier);
}
JAGE_SCHEMA_IMPL(ParticleLimitVelocity, 1, true) {
    b.doc("limit velocity over lifetime: dampens speed above the limit, and drag");
    JAGE_FIELD(enabled); JAGE_FIELD(separate_axes); JAGE_FIELD(world_space); JAGE_FIELD(limit); JAGE_FIELD(limit_y); JAGE_FIELD(limit_z);
    JAGE_FIELD(dampen).range(0, 1); JAGE_FIELD(drag); JAGE_FIELD(multiply_drag_by_size); JAGE_FIELD(multiply_drag_by_velocity);
}
JAGE_SCHEMA_IMPL(ParticleInheritVelocity, 1, true) { b.doc("the emitter's velocity passed to its particles"); JAGE_FIELD(enabled); JAGE_FIELD(mode); JAGE_FIELD(multiplier); }
JAGE_SCHEMA_IMPL(ParticleForce, 1, true) { b.doc("force over lifetime"); JAGE_FIELD(enabled); JAGE_FIELD(world_space); JAGE_FIELD(randomized); JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); }
JAGE_SCHEMA_IMPL(ParticleColorOverLifetime, 1, true) {
    b.doc("colour over the normalised lifetime, times the start colour");
    JAGE_FIELD(enabled); JAGE_FIELD(color).doc("sRGB colour or gradient over lifetime, with linear alpha");
}
JAGE_SCHEMA_IMPL(ParticleColorBySpeed, 1, true) {
    b.doc("colour by speed over range");
    JAGE_FIELD(enabled); JAGE_FIELD(color).doc("sRGB colour or gradient by speed, with linear alpha"); JAGE_FIELD(range);
}
JAGE_SCHEMA_IMPL(ParticleSizeOverLifetime, 1, true) { b.doc("size over the normalised lifetime, times the start size"); JAGE_FIELD(enabled); JAGE_FIELD(separate_axes); JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); }
JAGE_SCHEMA_IMPL(ParticleSizeBySpeed, 1, true) { b.doc("size by speed over range"); JAGE_FIELD(enabled); JAGE_FIELD(separate_axes); JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(range); }
JAGE_SCHEMA_IMPL(ParticleRotationOverLifetime, 1, true) { b.doc("angular velocity over lifetime, radians per second"); JAGE_FIELD(enabled); JAGE_FIELD(separate_axes); JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); }
JAGE_SCHEMA_IMPL(ParticleRotationBySpeed, 1, true) { b.doc("angular velocity by speed over range"); JAGE_FIELD(enabled); JAGE_FIELD(separate_axes); JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(range); }
JAGE_SCHEMA_IMPL(ParticleNoise, 1, true) {
    b.doc("turbulence: a smooth noise field moves, turns and scales the particles");
    JAGE_FIELD(enabled); JAGE_FIELD(separate_axes); JAGE_FIELD(strength); JAGE_FIELD(strength_y); JAGE_FIELD(strength_z); JAGE_FIELD(frequency).range(0.0001, 100);
    JAGE_FIELD(scroll_speed); JAGE_FIELD(damping).doc("strength scales with frequency"); JAGE_FIELD(octaves).range(1, 4); JAGE_FIELD(octave_multiplier).range(0, 1); JAGE_FIELD(octave_scale).range(1, 4);
    JAGE_FIELD(position_amount); JAGE_FIELD(rotation_amount); JAGE_FIELD(size_amount);
}
JAGE_SCHEMA_IMPL(ParticleCollision, 1, true) {
    b.doc("collision with planes, or with the world (the depth buffer on the GPU path, planes on the CPU path)");
    JAGE_FIELD(enabled); JAGE_FIELD(kind); JAGE_FIELD(planes).doc("entities whose xz plane (normal +y) particles bounce off"); JAGE_FIELD(dampen); JAGE_FIELD(bounce); JAGE_FIELD(lifetime_loss);
    JAGE_FIELD(min_kill_speed).range(0, 100000); JAGE_FIELD(max_kill_speed).range(0, 100000); JAGE_FIELD(radius_scale).range(0, 100); JAGE_FIELD(depth_thickness).range(0, 1000);
    JAGE_FIELD(collides_with); JAGE_FIELD(send_collision_messages);
}
JAGE_SCHEMA_IMPL(ParticleCollisionDecal, 1, true) {
    b.doc("a decal where a particle hits a collider (CPU path): at the hit point, along the surface normal, turned by a hash; pooled per world within the profile's max_decals");
    JAGE_FIELD(enabled); JAGE_FIELD(material).doc("a decal material (shader Decal); none or unbound: the built-in look"); JAGE_FIELD(look).doc("without a material: Scorch (a burn mark) or Wet (a dark, glossy spot)");
    JAGE_FIELD(size).doc("metres across, over the particle's normalised age at the hit"); JAGE_FIELD(depth).range(0.001, 100).doc("metres the box reaches through the surface");
    JAGE_FIELD(lifetime).range(0, 100000).doc("seconds a decal stays"); JAGE_FIELD(fade).range(0, 100000).doc("the last seconds over which it fades out");
    JAGE_FIELD(opacity).range(0, 1); JAGE_FIELD(probability).range(0, 1).doc("share of the hits that place a decal"); JAGE_FIELD(min_speed).range(0, 100000).doc("m/s: a slower hit places none");
    JAGE_FIELD(draw_distance).range(0, 1000000).doc("metres; the distance fade starts at 0.9 of it");
}
JAGE_STRUCT_IMPL(ParticleSubEmitter, 1) { JAGE_FIELD(emitter); JAGE_FIELD(type); JAGE_FIELD(inherit).doc("bits: 1 colour, 2 size, 4 rotation, 8 lifetime, 16 duration"); JAGE_FIELD(probability).range(0, 1); }
JAGE_SCHEMA_IMPL(ParticleSubEmitters, 1, true) { b.doc("particles that start other emitters at birth, collision or death"); JAGE_FIELD(emitters); }
JAGE_SCHEMA_IMPL(ParticleTextureSheet, 1, true) {
    b.doc("texture sheet animation: flipbook frames over lifetime, speed or time");
    JAGE_FIELD(enabled); JAGE_FIELD(tiles_x).range(1, 256); JAGE_FIELD(tiles_y).range(1, 256); JAGE_FIELD(animation); JAGE_FIELD(row_mode); JAGE_FIELD(row_index);
    JAGE_FIELD(frame_over_time).doc("0..1 over the sheet"); JAGE_FIELD(start_frame); JAGE_FIELD(cycle_count).range(0, 10000); JAGE_FIELD(time_mode); JAGE_FIELD(fps).range(0, 10000);
    JAGE_FIELD(speed_range); JAGE_FIELD(flip_u).range(0, 1); JAGE_FIELD(flip_v).range(0, 1);
}
JAGE_SCHEMA_IMPL(ParticleTrails, 1, true) {
    b.doc("trails behind particles, or ribbons through them");
    JAGE_FIELD(enabled); JAGE_FIELD(mode); JAGE_FIELD(ratio).range(0, 1); JAGE_FIELD(lifetime); JAGE_FIELD(min_vertex_distance).range(0, 100000); JAGE_FIELD(world_space);
    JAGE_FIELD(die_with_particles); JAGE_FIELD(texture_mode); JAGE_FIELD(size_affects_width); JAGE_FIELD(size_affects_lifetime); JAGE_FIELD(inherit_particle_color);
    JAGE_FIELD(color_over_lifetime).doc("sRGB gradient over lifetime, with linear alpha"); JAGE_FIELD(width_over_trail);
    JAGE_FIELD(color_over_trail).doc("sRGB gradient along the trail, with linear alpha"); JAGE_FIELD(ribbon_count).range(1, 256); JAGE_FIELD(max_points).range(2, 1024);
}
JAGE_SCHEMA_IMPL(ParticleRenderer, 1, true) {
    b.doc("how particles draw");
    JAGE_FIELD(material); JAGE_FIELD(trail_material); JAGE_FIELD(render_mode); JAGE_FIELD(mesh).doc("Mesh mode: the mesh every particle draws");
    JAGE_FIELD(sort_mode); JAGE_FIELD(sorting_fudge).doc("moves the system's sort depth"); JAGE_FIELD(min_particle_size).range(0, 10); JAGE_FIELD(max_particle_size).range(0, 10).doc("the largest particle as a share of the view height");
    JAGE_FIELD(camera_velocity_scale); JAGE_FIELD(velocity_scale); JAGE_FIELD(length_scale); JAGE_FIELD(alignment); JAGE_FIELD(pivot); JAGE_FIELD(flip); JAGE_FIELD(allow_roll); JAGE_FIELD(layers).mask_of("render_layers");
    JAGE_FIELD(sorting_layer).choices("sorting_layers").doc("sorting layer id; acts on transparent materials, opaque draws keep their state order"); JAGE_FIELD(order_in_layer).doc("order within the sorting layer; acts on transparent materials, opaque draws keep their state order");
    JAGE_FIELD(sprite).doc("without a material: the built-in sprite the particles draw"); JAGE_FIELD(blend).doc("without a material: alpha (colour over the scene) or additive (light)");
    JAGE_FIELD(soft_distance).range(0, 60).doc("without a material: metres over which a particle fades into the scene and the water behind it, 0 for no fade");
    JAGE_FIELD(brightness).range(0, 250).doc("without a material: scales the colour; above 1 the particle glows and the bloom picks it up");
}
JAGE_SCHEMA_IMPL(ParticleLod, 1, true) {
    b.doc("emission level of detail by camera distance; the profile's VFX lod_bias scales the distances");
    JAGE_FIELD(distance_1).range(0, 1000000); JAGE_FIELD(distance_2).range(0, 1000000); JAGE_FIELD(rate_1).range(0, 1); JAGE_FIELD(rate_2).range(0, 1); JAGE_FIELD(cull_distance).range(0, 1000000);
}
JAGE_STRUCT_IMPL(Particle, 2) {
    JAGE_FIELD(position); JAGE_FIELD(velocity); JAGE_FIELD(animated_velocity); JAGE_FIELD(rotation); JAGE_FIELD(angular_velocity); JAGE_FIELD(size_axes);
    JAGE_FIELD(size); JAGE_FIELD(lifetime); JAGE_FIELD(remaining); JAGE_FIELD(color).doc("sRGB start colour with linear alpha"); JAGE_FIELD(seed); JAGE_FIELD(id);
}
JAGE_SCHEMA_IMPL(ParticleData, 1, true) { b.presentation(); b.doc("the particles alive, oldest first (presentation state: outside the world hash)"); JAGE_FIELD(particles); }
JAGE_SCHEMA_IMPL(ParticleState, 1, true) {
    b.presentation();
    b.doc("the system's clock and emission state, written per frame by the VFX system (presentation state: outside the world hash)");
    JAGE_FIELD(time); JAGE_FIELD(elapsed); JAGE_FIELD(delay); JAGE_FIELD(emit_carry); JAGE_FIELD(distance_carry); JAGE_FIELD(last_position); JAGE_FIELD(serial); JAGE_FIELD(loops);
    JAGE_FIELD(seed); JAGE_FIELD(emitting); JAGE_FIELD(playing); JAGE_FIELD(finished); JAGE_FIELD(paused); JAGE_FIELD(on_gpu); JAGE_FIELD(gpu_issued); JAGE_FIELD(gpu_consumed); JAGE_FIELD(visible); JAGE_FIELD(lod_rate); JAGE_FIELD(bounds_min); JAGE_FIELD(bounds_max); JAGE_FIELD(burst_cycles);
}
JAGE_STRUCT_IMPL(TrailPoint, 1) { JAGE_FIELD(position); JAGE_FIELD(time); JAGE_FIELD(particle); JAGE_FIELD(width); JAGE_FIELD(color); }
JAGE_SCHEMA_IMPL(ParticleTrailData, 1, true) { b.presentation(); b.doc("the trail points of a particle system, by particle (presentation state: outside the world hash)"); JAGE_FIELD(points); }
JAGE_SCHEMA_IMPL(TrailRenderer, 1, true) {
    b.presentation();
    b.doc("a ribbon behind the entity (presentation state: outside the world hash)");
    JAGE_FIELD(emitting); JAGE_FIELD(time).range(0, 100000); JAGE_FIELD(min_vertex_distance).range(0, 100000); JAGE_FIELD(width); JAGE_FIELD(width_multiplier);
    JAGE_FIELD(color).doc("sRGB gradient along the trail, with linear alpha"); JAGE_FIELD(material); JAGE_FIELD(texture_mode); JAGE_FIELD(autodestruct); JAGE_FIELD(layers).mask_of("render_layers"); JAGE_FIELD(clock); JAGE_FIELD(points);
}
JAGE_SCHEMA_IMPL(ParticleEffect, 1, true) { b.doc("a particle asset placed in a scene: its emitters become children"); JAGE_FIELD(asset); JAGE_FIELD(spawned); }
JAGE_SCHEMA_IMPL(ParticleStop, 1, true) {
    b.doc("the stop count of a particle system in game steps: its Disable or Destroy fires when ticks reach end (hashed; vfx-late writes it)");
    JAGE_FIELD(ticks).doc("1/65536 base steps since the start"); JAGE_FIELD(end).doc("the count at which the stop action fires"); JAGE_FIELD(state);
    JAGE_FIELD(stopped).doc("Stop since the start"); JAGE_FIELD(awake).doc("the first enabled step ran");
    JAGE_FIELD(counted).doc("non-looping, no sub-emitter, Disable or Destroy: the count fires");
}
JAGE_SCHEMA_IMPL(TrailStop, 1, true) {
    b.doc("a trail renderer's autodestruct in game steps, with its time, emitting and autodestruct copied each step (hashed; vfx-late writes it)");
    JAGE_FIELD(idle).doc("1/65536 base steps without a move while emitting"); JAGE_FIELD(last); JAGE_FIELD(time); JAGE_FIELD(emitting); JAGE_FIELD(autodestruct);
}

JAGE_STRUCT_IMPL(ParticleGraphOverride, 1) {
    b.doc("an exposed property of the graph this entity changes; its type is the graph's");
    JAGE_FIELD(property).doc("the property's id in the graph"); JAGE_FIELD(value).doc("the numbers, x first. Graph colours store linear RGB and alpha. The Inspector picker uses sRGB");
    JAGE_FIELD(texture).doc("a texture property's texture"); JAGE_FIELD(mesh).doc("a mesh property's mesh"); JAGE_FIELD(point_cache).doc("a point cache property's cache");
}
JAGE_STRUCT_IMPL(ParticleGraphCurveOverride, 1) { b.doc("a curve property this entity changes"); JAGE_FIELD(property); JAGE_FIELD(curve); }
JAGE_STRUCT_IMPL(ParticleGraphGradientOverride, 1) {
    b.doc("a gradient property this entity changes"); JAGE_FIELD(property); JAGE_FIELD(gradient).doc("linear RGB and alpha keys with an sRGB preview");
}
JAGE_SCHEMA_IMPL(ParticleGraphCurves, 1, true) {
    b.doc("the curve and gradient overrides of a ParticleGraph entity (manual 49)");
    JAGE_FIELD(curves); JAGE_FIELD(gradients);
}
JAGE_SCHEMA_IMPL(ParticleGraph, 1, true) {
    b.doc("a VFX graph effect: every particle system of the asset, played by this entity (manual 49)");
    JAGE_FIELD(asset).doc("the vfx/<name>.vfxgraph.json effect"); JAGE_FIELD(playing).doc("the request: Play sets it, Stop clears it"); JAGE_FIELD(play_on_awake);
    JAGE_FIELD(seed).doc("the random seed when auto_random_seed is off"); JAGE_FIELD(auto_random_seed).doc("a seed from the entity and the play count");
    JAGE_FIELD(simulation_speed).range(0, 100); JAGE_FIELD(use_unscaled_time); JAGE_FIELD(stop_action).doc("fires the effect's stop bound in game steps after the start");
    JAGE_FIELD(culling).doc("what an effect out of view does"); JAGE_FIELD(overrides).doc("exposed properties changed on this entity. The sRGB picker saves linear RGB for graph colours");
}
JAGE_STRUCT_IMPL(ParticleGraphSystem, 1) { JAGE_FIELD(alive); JAGE_FIELD(capacity); JAGE_FIELD(spawned); JAGE_FIELD(dropped); JAGE_FIELD(on_gpu); JAGE_FIELD(enabled); }
JAGE_SCHEMA_IMPL(ParticleGraphState, 1, true) {
    b.presentation();
    b.doc("a graph effect's clock and per-system readouts, written per frame by the VFX system (presentation state: outside the world hash)");
    JAGE_FIELD(elapsed); JAGE_FIELD(seed); JAGE_FIELD(plays); JAGE_FIELD(playing); JAGE_FIELD(paused); JAGE_FIELD(finished); JAGE_FIELD(visible); JAGE_FIELD(culled); JAGE_FIELD(lod_rate);
    JAGE_FIELD(bounds_min); JAGE_FIELD(bounds_max); JAGE_FIELD(systems);
}

namespace jage::vfx {
void link_vfx_components() noexcept {}
}  // namespace jage::vfx

// an emitter, a trail renderer and a graph effect imply their state and stop count components; every Simulation gets the VFX system
static const jage::schema::Registration jage_vfx_registration{[] {
    using jage::ecs::type_id;
    for (const jage::ecs::TypeId t : {type_id<ParticleState>(), type_id<ParticleData>(), type_id<ParticleTrailData>(), type_id<ParticleShape>(), type_id<ParticleRenderer>(), type_id<ParticleStop>()}) jage::ecs::imply_component(type_id<ParticleEmitter>(), t);
    jage::ecs::imply_component(type_id<TrailRenderer>(), type_id<TrailStop>());
    for (const jage::ecs::TypeId t : {type_id<ParticleGraphState>(), type_id<ParticleStop>()}) jage::ecs::imply_component(type_id<ParticleGraph>(), t);
    jage::sim::register_world_systems(&jage::vfx::attach);
}};
