#pragma once
// The damaged physics sections of the parser's tests and the fuzz seeds (manual 35, "Snapshots"), made at the offsets the walker reports.
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "snapshot_walk.hpp"
#include "step.hpp"

namespace jage::physics::cases {

// A scene with every record the damage needs: resident static blocks and a compound, boxes with two free slots, a joint of every kind,
// contacts, events, a queued force, shape data, and changes since the last step: the falling box's size and a joint's breaking load.
inline bool build_scene(ecs::World& w, std::string& error) {
    link_physics_components();
    if (!reserve_static_blocks(w, 2, 1, error)) return false;
    for (std::uint32_t chunk = 0; chunk < 2; ++chunk) {
        std::vector<StaticRecord> records(chunk == 0 ? 3 : 1);
        const Vec3 at[3] = {{-6, 0.5f, 0}, {-6.6f, 2, 0}, {-6, 0.5f, 7}}, size[3] = {{4, 1, 4}, {0.5f, 2, 4}, {4, 1, 2}};
        for (std::size_t r = 0; r < records.size(); ++r) {
            records[r].stable_id = 0x4000'0001 + chunk * 16 + r;
            records[r].size = chunk == 0 ? size[r] : Vec3{0.5f, 1, 8};
            records[r].matrix[9] = chunk == 0 ? at[r].x : 6.0f;
            records[r].matrix[10] = chunk == 0 ? at[r].y : 0.5f;
            records[r].matrix[11] = chunk == 0 ? at[r].z : 0.0f;
        }
        StaticBlockDesc desc;
        desc.chunk = chunk;
        desc.records = records;
        PreparedBlock prepared;
        if (!prepare_static_block(desc, prepared, error) || !commit_static_blocks(w, std::span<PreparedBlock>(&prepared, 1), error)) return false;
    }
    const ecs::Entity floor = w.create<scene::Transform, Collider>();
    w.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    w.get<Collider>(floor)->size = {30, 1, 30};
    const ecs::Entity wedge = w.create<scene::Transform, Collider>();
    w.get<scene::Transform>(wedge)->position = {12, 0, 0};
    w.get<Collider>(wedge)->shape = ShapeKind::Convex;
    set_shape_data(w, wedge, ShapeData{{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {}, {}, 0, 1});
    const Vec3 places[11] = {{0, 0.4f, 0}, {0.8f, 0.4f, 0}, {1.6f, 0.4f, 0}, {0, 1.0f, 0}, {0.8f, 1.0f, 0}, {1.6f, 1.0f, 0},
                             {8, 0.4f, 3}, {8, 0.4f, -3}, {-6.12f, 1.25f, 0}, {3.5f, 0.4f, 0}, {0, 40, -6}};
    std::vector<ecs::Entity> boxes;
    for (const Vec3& at : places) {
        const ecs::Entity b = w.create<scene::Transform, Collider, RigidBody>();
        w.get<scene::Transform>(b)->position = at;
        w.get<Collider>(b)->size = {0.5f, 0.5f, 0.5f};
        boxes.push_back(b);
    }
    const auto join = [&w](ecs::Entity a, ecs::Entity b, JointKind kind) {
        w.add(a, ecs::type_id<Joint>());
        Joint& j = *w.get<Joint>(a);
        j.kind = kind;
        j.body_b = schema::EntityRef{b.id()};
    };
    join(boxes[1], boxes[0], JointKind::Hinge);
    join(boxes[2], boxes[5], JointKind::Hinge);
    join(boxes[4], boxes[3], JointKind::Point);
    join(boxes[9], boxes[2], JointKind::Fixed);
    join(boxes[3], boxes[0], JointKind::SwingTwist);
    for (int s = 0; s < 5; ++s) step(w, 1.0f / 60);
    w.destroy(boxes[6]);
    w.destroy(boxes[7]);
    for (int s = 0; s < 25; ++s) step(w, 1.0f / 60);
    add_force(w, boxes[5], {0, 3, 0});
    w.get<Collider>(boxes[10])->size = {0.6f, 0.5f, 0.5f};
    w.get<Joint>(boxes[4])->break_force = 1.0e6f;
    return true;
}

enum class Damage : std::uint8_t {
    // refused
    StaticActive, BodyIdBit, ActiveNoBool, SleepingMoving, SleepFlag, JointTwice, JointKindUnknown, JointKindSwapped, ConstraintEnabled, ConstraintIndexTwice,
    ConstraintIndexBeyond, HingeMotorOn, SwingMotorOn, TwistMotorOn, SlotTwice, FreeSlotTwice, FreeSlotUsed, SlotInBlocks, FreeSlotInBlocks, NextSlotInBlocks,
    ResidentUnsorted, HistoryUnsorted, PairCountZero, HistoryLayer, PairTwice, PairSelf, ManifoldTwice, ManifoldNoPoints, ManifoldForeignBodies, CcdIsManifold, CcdBodyIdBit,
    PairsBeyond, ManifoldsBeyond, ContactsBeyond, ShapeDataMissing, RecipeOfAnotherShape, CarriedJointKind, RebuiltUnknown, RetiredPoseTwice, RetiredPoseKept,
    // cold
    RotationScaled, RotationNaN, StepTimeTiny, StepTimeDenormal, StepTimeShort, StepTimeLong, GravityBeyond, PositionBeyond, VelocityBeyond, ForceBeyond,
    SleepRadiusNegative, PairDeltaBeyond, PairDeltaRotation, ContactNormalZero, FrictionBeyond, ContactPointBeyond, ContactImpulseBeyond,
    ConstraintImpulseBeyond, ConstraintTargetBeyond, ConstraintTargetRotation, TablePoseBeyond, TableRotation, QueuedForceBeyond, EventBeyond,
    HistoryPoseBeyond, ShapeInputBeyond, ShapeArrayBeyond, CarriedJointBeyond, RetiredPoseBeyond, SubShapeMissing, JointOtherKind,
    Count,
};

// Just beyond each limit of the value tier.
inline constexpr float kBeyondLength = 1.0001e9f, kBeyondLocal = 1.0001e5f, kBeyondImpulse = 1.0001e12f;
inline constexpr double kBeyondLengthDouble = 1.0001e9;

// The section with one field damaged; empty when the section is not sound or holds no record the damage needs.
inline std::vector<std::uint8_t> damaged(std::span<const std::uint8_t> section, Damage d) {
    using namespace detail;
    WalkedSection w;
    std::string why;
    if (walk_section(section, &w, why) != SectionVerdict::Sound) return {};
    std::vector<std::uint8_t> s(section.begin(), section.end());
    const auto get = [&s](std::size_t at) { std::uint32_t v = 0; std::memcpy(&v, s.data() + at, sizeof v); return v; };
    const auto set = [&s](std::size_t at, std::uint32_t v) { std::memcpy(s.data() + at, &v, sizeof v); };
    const auto put = [&s](std::size_t at, const void* v, std::size_t n) { std::memcpy(s.data() + at, v, n); };
    const auto floats = [&put](std::size_t at, std::initializer_list<float> v) { put(at, v.begin(), v.size() * sizeof(float)); };
    const auto doubles = [&put](std::size_t at, std::initializer_list<double> v) { put(at, v.begin(), v.size() * sizeof(double)); };
    const auto copy = [&s](std::size_t to, std::size_t from, std::size_t n) { std::memmove(s.data() + to, s.data() + from, n); };
    // a part of Jolt's grows or shrinks by `delta` bytes at `at`; its length stands before its first byte
    const auto resize = [&s, &get, &set](std::size_t part, std::size_t at, std::ptrdiff_t delta) {
        if (delta < 0) s.erase(s.begin() + static_cast<std::ptrdiff_t>(at), s.begin() + static_cast<std::ptrdiff_t>(at) - delta);
        else s.insert(s.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::size_t>(delta), std::uint8_t{0});
        set(part - 4, static_cast<std::uint32_t>(static_cast<std::ptrdiff_t>(get(part - 4)) + delta));
    };
    const WalkedBody* fixed = nullptr;
    const WalkedBody* moving = nullptr;
    const WalkedBody* fastest = nullptr;
    float speed = 0;
    for (const WalkedBody& b : w.bodies) {
        if (!b.moving && fixed == nullptr) fixed = &b;
        if (b.moving && moving == nullptr) moving = &b;
        const float v = b.linear[0] * b.linear[0] + b.linear[1] * b.linear[1] + b.linear[2] * b.linear[2];
        if (b.moving && b.active == 1 && v > speed) { speed = v; fastest = &b; }
    }
    const auto constraint = [&w](JointKind kind) -> const WalkedConstraint* {
        for (const WalkedConstraint& c : w.constraints) if (c.kind == static_cast<std::uint8_t>(kind)) return &c;
        return nullptr;
    };
    const auto joint_of = [&w](const WalkedConstraint& c) { return w.joints_at + 4 + c.index * kJointRecordBytes; };
    const std::uint32_t block_base = get(w.next_slot_at + 4), block_end = block_base + get(w.next_slot_at + 8) * get(w.next_slot_at + 12);
    const auto block_body = [block_base, block_end](std::uint32_t id) { return (id & 0x7F'FFFFu) >= block_base && (id & 0x7F'FFFFu) < block_end; };
    const WalkedConstraint* hinge = constraint(JointKind::Hinge);
    const WalkedConstraint* swing = constraint(JointKind::SwingTwist);
    const std::size_t first_manifold = w.manifolds.empty() ? 0 : w.manifolds[0].at;
    // `count` one-point manifolds in front of the first manifold of a pair of two entities' bodies, keyed below it; their first key
    const auto more_manifolds = [&](std::uint32_t count, std::uint32_t key[4]) {
        for (std::size_t i = 0; i < w.manifolds.size(); ++i) {
            const WalkedManifold& m = w.manifolds[i];
            if ((i > 0 && w.manifolds[i - 1].pair == m.pair) || block_body(get(m.at)) || block_body(get(m.at + 8)) || get(m.at + 4) == 0) continue;
            float normal[3] = {};
            std::memcpy(normal, s.data() + m.at + kManifoldNormalAt, sizeof normal);
            const std::size_t pair_at = w.pairs[m.pair];
            key[0] = get(m.at);
            key[1] = get(m.at + 4) - 1;
            key[2] = get(m.at + 8);
            key[3] = 0;
            const std::size_t at = m.at, bytes = kManifoldBytes + kPointBytes;
            resize(w.contacts_at, at, static_cast<std::ptrdiff_t>(count * bytes));
            set(pair_at + kPairBytes, get(pair_at + kPairBytes) + count);
            const std::uint16_t one = 1;
            const float point[7] = {0, -0.25f, 0.1f, 0, 0.25f, 0.1f, 0};
            for (std::uint32_t n = 0; n < count; ++n) {
                const std::uint32_t k[4] = {key[0], key[1], key[2], n};
                const std::size_t r = at + n * bytes;
                put(r, k, sizeof k);
                put(r + kManifoldPointsAt, &one, sizeof one);
                put(r + kManifoldNormalAt, normal, sizeof normal);
                put(r + kManifoldBytes, point, sizeof point);
            }
            return count * bytes;
        }
        return std::size_t{0};
    };
    switch (d) {
        case Damage::StaticActive: if (fixed == nullptr) return {}; s[fixed->at + kBodyActiveAt] = 1; return s;
        case Damage::BodyIdBit: {
            if (w.bodies.empty()) return {};
            const std::size_t at = w.table_bodies_at + 4 + 8 + 8;  // count, entity, shape hash
            const std::uint32_t id = get(at);
            for (const WalkedBody& b : w.bodies) {
                if (b.id != id) continue;
                set(at, id | kBodyIdBroadPhaseBit);
                set(b.at, id | kBodyIdBroadPhaseBit);
                return s;
            }
            return {};
        }
        case Damage::ActiveNoBool: if (moving == nullptr) return {}; s[moving->at + kBodyActiveAt] = 2; return s;
        case Damage::SleepingMoving: if (fastest == nullptr) return {}; s[fastest->at + kBodyActiveAt] = 0; return s;
        case Damage::SleepFlag: if (moving == nullptr) return {}; s[moving->at + kBodyAllowSleepingAt] = 2; return s;
        case Damage::JointTwice:
            if (get(w.joints_at) < 2) return {};
            copy(w.joints_at + 4 + kJointRecordBytes, w.joints_at + 4, kJointRecordBytes);
            return s;
        case Damage::JointKindUnknown: if (get(w.joints_at) < 1) return {}; s[w.joints_at + 4 + 16] = 6; return s;
        case Damage::JointKindSwapped: {
            if (w.constraints.empty()) return {};
            const WalkedConstraint& last = w.constraints.back();
            s[joint_of(last) + 16] = static_cast<std::uint8_t>(last.kind == static_cast<std::uint8_t>(JointKind::Point) ? JointKind::Fixed : JointKind::Point);
            return s;
        }
        case Damage::ConstraintEnabled: if (w.constraints.empty()) return {}; s[w.constraints[0].at + 4 + kConstraintEnabledAt] = 2; return s;
        case Damage::ConstraintIndexTwice:
            for (std::size_t i = 0; i < w.constraints.size(); ++i)
                for (std::size_t j = i + 1; j < w.constraints.size(); ++j)
                    if (w.constraints[i].kind == w.constraints[j].kind) { set(w.constraints[j].at, w.constraints[i].index); return s; }
            return {};
        case Damage::ConstraintIndexBeyond: if (w.constraints.empty()) return {}; set(w.constraints[0].at, static_cast<std::uint32_t>(w.constraints.size())); return s;
        case Damage::HingeMotorOn:
            if (hinge == nullptr) return {};
            set(hinge->at + 4 + kConstraintLayouts[2].motor_at[0], 2);
            floats(hinge->at + 4 + kConstraintLayouts[2].targets_at + 4, {1.0e9f});
            return s;
        case Damage::SwingMotorOn: if (swing == nullptr) return {}; set(swing->at + 4 + kConstraintLayouts[3].motor_at[0], 1); return s;
        case Damage::TwistMotorOn: if (swing == nullptr) return {}; set(swing->at + 4 + kConstraintLayouts[3].motor_at[1], 3); return s;
        case Damage::SlotTwice:
            if (get(w.slots_at) < 2) return {};
            set(w.slots_at + 4 + kSlotBytes + kSlotIndexAt, get(w.slots_at + 4 + kSlotIndexAt));
            return s;
        case Damage::FreeSlotTwice: if (get(w.free_slots_at) < 2) return {}; set(w.free_slots_at + 8, get(w.free_slots_at + 4)); return s;
        case Damage::FreeSlotUsed:
            if (get(w.slots_at) < 1 || get(w.free_slots_at) < 1) return {};
            set(w.free_slots_at + 4, get(w.slots_at + 4 + kSlotIndexAt));
            return s;
        case Damage::SlotInBlocks: if (block_end == block_base || get(w.slots_at) < 1) return {}; set(w.slots_at + 4 + kSlotIndexAt, block_base); return s;
        case Damage::FreeSlotInBlocks: if (block_end == block_base || get(w.free_slots_at) < 1) return {}; set(w.free_slots_at + 4, block_base); return s;
        case Damage::NextSlotInBlocks: if (block_end == block_base) return {}; set(w.next_slot_at, block_end - 1); return s;
        case Damage::ResidentUnsorted: {
            if (get(w.resident_at) < 2) return {};
            const std::uint32_t first = get(w.resident_at + 4), second = get(w.resident_at + 4 + kResidentBytes);
            set(w.resident_at + 4, second);
            set(w.resident_at + 4 + kResidentBytes, first);
            return s;
        }
        case Damage::HistoryUnsorted: {
            if (get(w.history_at) < 2) return {};
            const std::size_t second = w.history_at + 4 + 12 + get(w.history_at + 4 + 8) * kHistoryRecordBytes;
            copy(second, w.history_at + 4, 8);
            return s;
        }
        case Damage::PairCountZero: if (get(w.pair_counts_at) < 1) return {}; set(w.pair_counts_at + 4 + kPairCountAt, 0); return s;
        case Damage::HistoryLayer: {
            if (get(w.history_at) < 1 || get(w.history_at + 4 + 8) < 1) return {};
            const std::size_t at = w.history_at + 4 + 12 + kHistoryLayerAt;
            set(at, get(at) | (1u << 23));
            return s;
        }
        case Damage::PairTwice: if (w.pairs.size() < 2) return {}; copy(w.pairs[1], w.pairs[0], 8); return s;
        case Damage::PairSelf: if (w.pairs.empty()) return {}; copy(w.pairs[0] + 4, w.pairs[0], 4); return s;
        case Damage::ManifoldTwice:
            for (std::size_t m = 1; m < w.manifolds.size(); ++m)
                if (w.manifolds[m].pair == w.manifolds[m - 1].pair) { copy(w.manifolds[m].at, w.manifolds[m - 1].at, kManifoldKeyBytes); return s; }
            return {};
        case Damage::ManifoldNoPoints: {
            if (w.manifolds.empty()) return {};
            const WalkedManifold& m = w.manifolds[0];
            const std::uint16_t none = 0;
            put(m.at + kManifoldPointsAt, &none, sizeof none);
            resize(w.contacts_at, m.at + kManifoldBytes, -static_cast<std::ptrdiff_t>(m.points * kPointBytes));
            return s;
        }
        case Damage::ManifoldForeignBodies: if (w.manifolds.empty()) return {}; set(first_manifold, 0x7F'FFFFu); return s;
        case Damage::CcdIsManifold:
        case Damage::CcdBodyIdBit: {
            if (w.manifolds.empty() || get(w.ccd_at) != 0) return {};
            set(w.ccd_at, 1);
            resize(w.contacts_at, w.ccd_at + 4, static_cast<std::ptrdiff_t>(kManifoldKeyBytes));
            copy(w.ccd_at + 4, first_manifold, kManifoldKeyBytes);
            if (d == Damage::CcdBodyIdBit) set(w.ccd_at + 4, get(first_manifold) | kBodyIdBroadPhaseBit);
            return s;
        }
        case Damage::PairsBeyond: {
            if (w.pairs.size() > kMaxBodyPairs) return {};
            const std::uint32_t extra = kMaxBodyPairs + 1 - static_cast<std::uint32_t>(w.pairs.size());
            const std::size_t bytes = kPairBytes + 4;
            resize(w.contacts_at, w.ccd_at, static_cast<std::ptrdiff_t>(extra * bytes));
            set(w.contacts_at + 1, kMaxBodyPairs + 1);
            for (std::uint32_t n = 0; n < extra; ++n) {
                const std::uint32_t key[2] = {n, 0xFFFF'FFF0u};  // above every pair Jolt saved, in order
                put(w.ccd_at + n * bytes, key, sizeof key);
            }
            return s;
        }
        case Damage::ManifoldsBeyond: {
            std::uint32_t key[4] = {};
            if (more_manifolds(kMaxContacts + 32, key) == 0) return {};  // the review's case, beyond what Jolt's step replays
            return s;
        }
        case Damage::ContactsBeyond: {
            std::uint32_t key[4] = {};
            const std::uint32_t extra = kMaxContacts - static_cast<std::uint32_t>(w.manifolds.size());
            if (w.manifolds.size() >= kMaxContacts || get(w.ccd_at) != 0) return {};
            const std::size_t grown = more_manifolds(extra, key);
            if (grown == 0) return {};
            const std::size_t ccd = w.ccd_at + grown;
            set(ccd, 1);
            resize(w.contacts_at, ccd + 4, static_cast<std::ptrdiff_t>(kManifoldKeyBytes));
            key[3] = extra;  // the pair's next key, no manifold's
            put(ccd + 4, key, sizeof key);
            return s;
        }
        case Damage::RotationScaled: {
            if (moving == nullptr) return {};
            floats(moving->at + kBodyRotationAt, {moving->rotation[0] * 2.0f, moving->rotation[1] * 2.0f, moving->rotation[2] * 2.0f, moving->rotation[3] * 2.0f});
            return s;
        }
        case Damage::RotationNaN: if (moving == nullptr) return {}; floats(moving->at + kBodyRotationAt, {std::numeric_limits<float>::quiet_NaN()}); return s;
        case Damage::StepTimeTiny: floats(w.bodies_at + 1, {1.0e-30f}); return s;
        case Damage::StepTimeDenormal: floats(w.bodies_at + 1, {std::numeric_limits<float>::denorm_min()}); return s;
        case Damage::StepTimeShort: floats(w.bodies_at + 1, {0.99e-4f}); return s;
        case Damage::StepTimeLong: floats(w.bodies_at + 1, {1.0001f}); return s;
        case Damage::GravityBeyond: floats(w.bodies_at + 1 + 4 + 4, {-kBeyondLength}); return s;
        case Damage::PositionBeyond: if (moving == nullptr) return {}; doubles(moving->at + kBodyPositionAt, {kBeyondLengthDouble}); return s;
        case Damage::VelocityBeyond: if (fastest == nullptr) return {}; floats(fastest->at + kBodyLinearAt, {kBeyondLength}); return s;
        case Damage::ForceBeyond: if (moving == nullptr) return {}; floats(moving->at + kBodyAngularAt + 12, {kBeyondImpulse}); return s;
        case Damage::SleepRadiusNegative: if (moving == nullptr) return {}; floats(moving->at + kBodyAngularAt + 60 + 12, {-1.0f}); return s;
        case Damage::PairDeltaBeyond: if (w.pairs.empty()) return {}; floats(w.pairs[0] + 8, {kBeyondLength}); return s;
        case Damage::PairDeltaRotation: if (w.pairs.empty()) return {}; floats(w.pairs[0] + 20, {3.0f}); return s;
        case Damage::ContactNormalZero: if (w.manifolds.empty()) return {}; floats(first_manifold + kManifoldNormalAt, {0, 0, 0}); return s;
        case Damage::FrictionBeyond: if (w.manifolds.empty()) return {}; floats(first_manifold + kManifoldNormalAt + 12, {kBeyondImpulse}); return s;
        case Damage::ContactPointBeyond: if (w.manifolds.empty()) return {}; floats(first_manifold + kManifoldBytes, {kBeyondLocal}); return s;
        case Damage::ContactImpulseBeyond: if (w.manifolds.empty()) return {}; floats(first_manifold + kManifoldBytes + 24, {kBeyondImpulse}); return s;
        case Damage::ConstraintImpulseBeyond: if (w.constraints.empty()) return {}; floats(w.constraints[0].at + 4 + 1, {kBeyondImpulse}); return s;
        case Damage::ConstraintTargetBeyond: if (hinge == nullptr) return {}; floats(hinge->at + 4 + kConstraintLayouts[2].targets_at, {kBeyondLength}); return s;
        case Damage::ConstraintTargetRotation: if (swing == nullptr) return {}; floats(swing->at + 4 + kConstraintLayouts[3].bytes - 16, {2, 0, 0, 0}); return s;
        case Damage::TablePoseBeyond: if (get(w.table_bodies_at) < 1) return {}; floats(w.table_bodies_at + 4 + kTableSeenPositionAt, {kBeyondLength}); return s;
        case Damage::TableRotation: if (get(w.table_bodies_at) < 1) return {}; floats(w.table_bodies_at + 4 + kTableWorldRotationAt, {0, 0, 0, 2}); return s;
        case Damage::QueuedForceBeyond: if (get(w.forces_at) < 1) return {}; floats(w.forces_at + 4 + kForceValueAt, {kBeyondImpulse}); return s;
        case Damage::EventBeyond: if (get(w.events_at) < 1) return {}; doubles(w.events_at + 4 + kEventPointAt, {kBeyondLengthDouble}); return s;
        case Damage::HistoryPoseBeyond: if (get(w.history_at) < 1 || get(w.history_at + 4 + 8) < 1) return {}; doubles(w.history_at + 4 + 12 + kHistoryPositionAt, {kBeyondLengthDouble}); return s;
        case Damage::ShapeDataMissing: if (w.shape_data_at == 0 || get(w.shape_data_at) < 1) return {}; set(w.shape_data_at + 4 + 8, get(w.geometry_at) + 1); return s;
        case Damage::RecipeOfAnotherShape: if (get(w.leaving_at) < 1) return {}; floats(w.recipes_at + 4 + get(w.leaving_at + 8) * kPlainRecipeBytes + kRecipeMassAt, {5.0f}); return s;
        case Damage::CarriedJointKind: if (get(w.carried_joints_at) < 1) return {}; s[w.carried_joints_at + 4 + kCarriedKindAt] = static_cast<std::uint8_t>(JointKind::Fixed); return s;
        case Damage::RebuiltUnknown: {
            if (get(w.rebuilt_at) != 0 || get(w.free_slots_at) < 1) return {};
            const std::uint32_t index = get(w.free_slots_at + 4);
            set(w.rebuilt_at, 1);
            s.insert(s.begin() + static_cast<std::ptrdiff_t>(w.rebuilt_at + 4), 4, std::uint8_t{0});
            set(w.rebuilt_at + 4, index);
            return s;
        }
        case Damage::RetiredPoseTwice: if (get(w.retired_at) < 2) return {}; copy(w.retired_at + 4 + kRetiredPoseBytes, w.retired_at + 4, 12); return s;
        case Damage::RetiredPoseKept: if (get(w.retired_at) < 1 || get(w.history_at + 4 + 8) < 1) return {}; set(w.retired_at + 4, 0); copy(w.retired_at + 8, w.history_at + 4 + 12, 8); return s;
        case Damage::ShapeInputBeyond: if (get(w.retired_at) < 1) return {}; floats(w.recipes_at + 4 + get(w.retired_at + 4 + kRetiredPoseBytes - 4) * kPlainRecipeBytes + kRecipeMassAt, {kBeyondLength}); return s;
        case Damage::ShapeArrayBeyond: if (w.geometry_at == 0) return {}; floats(w.geometry_at + 4 + kGeometryPointAt, {kBeyondLength}); return s;
        case Damage::CarriedJointBeyond: if (get(w.carried_joints_at) < 1) return {}; floats(w.carried_joints_at + 4 + kCarriedAnchorAt, {kBeyondLength}); return s;
        case Damage::RetiredPoseBeyond: if (get(w.retired_at) < 1) return {}; doubles(w.retired_at + 4 + kRetiredPositionAt, {kBeyondLengthDouble}); return s;
        case Damage::SubShapeMissing:
            for (std::size_t i = 0; i < w.manifolds.size(); ++i) {
                const WalkedManifold& m = w.manifolds[i];
                const bool last = i + 1 == w.manifolds.size() || w.manifolds[i + 1].pair != m.pair;  // the largest id keeps the pair's order
                const std::size_t side = block_body(get(m.at)) ? 0 : block_body(get(m.at + 8)) ? 8 : 1;
                if (last && side != 1) { set(m.at + side + 4, 0xFFFF'FFFFu); return s; }
            }
            return {};
        case Damage::JointOtherKind: {
            if (hinge == nullptr) return {};
            s[joint_of(*hinge) + 16] = static_cast<std::uint8_t>(JointKind::Point);
            const std::size_t record = hinge->at + 4;
            resize(w.constraints_at, record + kConstraintLayouts[1].bytes, -static_cast<std::ptrdiff_t>(kConstraintLayouts[2].bytes - kConstraintLayouts[1].bytes));
            s[record + kConstraintEnabledAt] = 1;
            floats(record + 1, {0, 0, 0});
            return s;
        }
        case Damage::Count: break;
    }
    return {};
}

}  // namespace jage::physics::cases
