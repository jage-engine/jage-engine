// Hand animation libraries (manual 32, "Hand animation library"): Handcraft's takes on the engine's mannequin.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>

#include "jage/animation/components.hpp"
#include "jage/animation/hands.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;
namespace p = jage::platform;

namespace {
using an::IkSlot;
using an::Side;
using an::Vec3;

struct Library {
    an::HandLibrary lib;
    jage::assets::Model bank;
    bool ok = false;
    Library() {
        std::string error;
        ok = an::load_hand_library(JAGE_HANDCRAFT_DIR, lib, bank, error);
        if (!ok) std::printf("    %s\n", error.c_str());
    }
};
const Library& library() { static const Library l; return l; }

struct Mannequin {
    an::Skeleton rig;
    an::Avatar avatar;
    std::string check;
    Mannequin() {
        jage::assets::Model m;
        std::vector<int> joints;
        std::string error;
        if (!an::load_model_file(JAGE_ANIMATION_FIXTURES "/ue5-mannequin/ue5-mannequin-apose.gltf", m, error) || !an::skeleton_from_model(m, 0, rig, joints, error)) std::printf("    %s\n", error.c_str());
        avatar = an::auto_map(rig, *an::builtin_profile("humanoid"));
        check = an::check_rig(rig, *an::builtin_profile("humanoid")).line;
    }
};
const Mannequin& mannequin() { static const Mannequin m; return m; }

bool source_rig(Side side, an::Skeleton& rig) {
    const auto& b = library().bank;
    const std::string hand = side == Side::Left ? "hand_l" : "hand_r";
    for (std::size_t s = 0; s < b.skins.size(); ++s)
        for (const int j : b.skins[s].joints)
            if (b.nodes[static_cast<std::size_t>(j)].name == hand) {
                std::vector<int> joints;
                std::string error;
                return an::skeleton_from_model(b, static_cast<int>(s), rig, joints, error);
            }
    return false;
}

an::HandRetarget onto(const an::Skeleton& target, const an::Avatar* avatar, Side side) {
    an::Skeleton src;
    an::HandRig a, b;
    an::HandRetarget r;
    std::string error;
    if (!source_rig(side, src) || !an::hand_rig(src, nullptr, side, a, error) || !an::hand_rig(target, avatar, side, b, error) || !an::make_hand_retarget(a, b, r, error)) std::printf("    %s\n", error.c_str());
    return r;
}
an::HandRetarget onto_mannequin(Side side) { return onto(mannequin().rig, &mannequin().avatar, side); }

an::ClipSource bake(const char* take, Side side, const char* prop = "") {
    an::ClipSource out;
    std::string error;
    const an::HandTake* t = library().lib.find(take);
    if (t == nullptr || !an::bake_hand_take(library().lib, *t, side, library().bank, mannequin().rig, onto_mannequin(side), an::HandBake{false, prop}, out, error))
        std::printf("    %s: %s\n", take, error.c_str());
    return out;
}

std::string hex(std::uint64_t id) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(id));
    return b;
}

// a graph of one state per layer: layer 0 plays clip `base`, each further layer its clip through its mask (0: every bone)
void register_graph(std::uint64_t id, std::uint64_t base, std::initializer_list<std::pair<std::uint64_t, std::uint64_t>> layers) {
    an::Graph g;
    g.name = "hands";
    std::vector<std::pair<std::uint64_t, std::uint64_t>> all{{base, 0}};
    all.insert(all.end(), layers.begin(), layers.end());
    for (std::size_t i = 0; i < all.size(); ++i) {
        g.motions.push_back(an::Motion{"M" + std::to_string(i), hex(all[i].first), an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::Layer l;
        l.name = "L" + std::to_string(i);
        if (all[i].second != 0) l.mask = hex(all[i].second);
        an::State st;
        st.name = "S";
        st.path = l.name + ".S";
        st.motion = static_cast<int>(i);
        l.states.push_back(st);
        an::Machine m;
        m.path = m.name = l.name;
        m.default_state = 0;
        m.states.push_back(0);
        l.machines.push_back(m);
        g.layers.push_back(l);
    }
    an::register_graph(id, g);
}

// the mannequin's rest as a one-second loop, the right index finger's middle bone moved out and scaled
constexpr float kIdleStretch = 1.25f, kIdleScale = 1.1f;
an::ClipSource idle() {
    an::ClipSource src;
    src.name = "Idle";
    src.duration = 1;
    src.sample_rate = 60;
    src.settings.loop = true;
    an::BoneCurves c;
    c.bone = "pelvis";
    c.has_r = true;
    const an::Quat q = mannequin().rig.rest[static_cast<std::size_t>(mannequin().rig.find("pelvis"))].r;
    const float v[4] = {q.x, q.y, q.z, q.w};
    for (int a = 0; a < 4; ++a) c.r[a].keys = {{0, v[a], 0, 0, false}, {1, v[a], 0, 0, false}};
    src.bones.push_back(c);
    for (const char* name : {"index_02_r"}) {
        an::BoneCurves f;
        f.bone = name;
        f.has_t = f.has_s = true;
        const Vec3 t = an::mul(mannequin().rig.rest[static_cast<std::size_t>(mannequin().rig.find(name))].t, kIdleStretch);
        const float tv[3] = {t.x, t.y, t.z};
        for (int a = 0; a < 3; ++a) {
            f.t[a].keys = {{0, tv[a], 0, 0, false}, {1, tv[a], 0, 0, false}};
            f.s[a].keys = {{0, kIdleScale, 0, 0, false}, {1, kIdleScale, 0, 0, false}};
        }
        src.bones.push_back(f);
    }
    return src;
}

struct Scene {
    ecs::World w;
    ecs::Entity player;
    Scene() {
        an::reset_system();
        an::link_animation_components();
        an::register_avatar(1, mannequin().avatar);
        an::register_clip(1, an::compress(idle(), an::Compression{}, &mannequin().rig));
        player = actor(1);
    }
    ecs::Entity actor(std::uint64_t graph) {
        const auto e = w.create<an::Animator, sc::Transform, sc::LocalToWorld>();
        auto& a = *w.get<an::Animator>(e);
        a.graph.id = graph;
        a.avatar.id = 1;
        w.get<sc::LocalToWorld>(e)->value = an::matrix({});
        return e;
    }
    an::Pose frame(ecs::Entity e, float dt) {
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        an::Pose out;
        mannequin().rig.to_model(an::last_pose(w, e), out);
        return out;
    }
};
int bone(const char* name) { return mannequin().rig.find(name); }
// a frame of a take's finger clip on the library's own hand
an::Pose take_pose(const an::Skeleton& src, const char* take, Side side, std::uint32_t frame) {
    an::Pose out = src.rest;
    const an::HandTake* t = library().lib.find(take);
    an::ClipSource fingers;
    std::string error;
    for (std::size_t i = 0; t != nullptr && i < library().bank.clips.size(); ++i)
        if (library().bank.clips[i].name == t->clips[side == Side::Left ? 0 : 1] && an::clip_from_model(library().bank, i, fingers, error)) break;
    const float time = static_cast<float>(frame) / 60;
    for (const an::BoneCurves& b : fingers.bones)
        if (const int i = src.find(b.bone); i >= 0 && b.has_r) out[static_cast<std::size_t>(i)].r = an::qnormalize({b.r[0].evaluate(time), b.r[1].evaluate(time), b.r[2].evaluate(time), b.r[3].evaluate(time)});
    return out;
}
float gap(Vec3 a, Vec3 b) { return an::length(an::sub(a, b)); }
float turn(an::Quat a, an::Quat b) { return an::qangle(an::qnormalize(an::qmul(an::qconj(a), b))); }
}  // namespace

JAGE_TEST(hands, the_library_imports_its_bank_catalog_masks_and_object_paths) {
    const Library& l = library();
    JAGE_CHECK(l.ok);
    if (!l.ok) return;
    std::printf("    %zu takes in %zu groups at %.0f fps, %zu bank clips\n", l.lib.takes.size(), l.lib.groups.size(), static_cast<double>(l.lib.rate), l.bank.clips.size());
    JAGE_CHECK(l.lib.takes.size() == 64 && l.lib.groups.size() == 8 && l.lib.rate == 60 && l.bank.clips.size() == 256);
    JAGE_CHECK(l.lib.masks[0].size() == 15 && l.lib.masks[1].size() == 15 && l.lib.masks[0][0] == "index_01_l");
    const an::HandTake* rail = l.lib.find("Rail");
    JAGE_CHECK(rail != nullptr && rail->frames == 187 && std::abs(rail->duration - 186.0f / 60) < 1e-6f && rail->contacts.size() == 5);
    if (rail != nullptr) {
        const auto lock = std::find_if(rail->events.begin(), rail->events.end(), [](const an::HandEvent& e) { return e.label == "Lock"; });
        JAGE_CHECK(lock != rail->events.end() && lock->frame == 74 && lock->digits == 31);
    }
    std::size_t paths = 0;
    for (const an::HandTake& t : l.lib.takes) {
        if (t.prop && !t.prop->path.empty()) ++paths;
        for (const auto& c : t.clips) JAGE_CHECK(std::any_of(l.bank.clips.begin(), l.bank.clips.end(), [&](const auto& b) { return b.name == c; }));
    }
    std::printf("    %zu object paths\n", paths);
    JAGE_CHECK(paths == 39);
    // the bank's hands are no humanoid body; the mannequin's fingers are all mapped
    std::printf("    bank: %s\n    mannequin: %s\n", an::check_model_rig(l.bank, *an::builtin_profile("humanoid")).line.c_str(), mannequin().check.c_str());
    for (const Side side : {Side::Left, Side::Right}) {
        an::HandRig r;
        std::string error;
        JAGE_CHECK(an::hand_rig(mannequin().rig, &mannequin().avatar, side, r, error) && r.missing.empty());
    }
}

JAGE_TEST(hands, retargeted_fingers_point_and_bend_as_the_library_hand_does_on_the_mannequin) {
    for (const Side side : {Side::Left, Side::Right}) {
        an::Skeleton src;
        JAGE_CHECK(source_rig(side, src));
        const an::HandRetarget r = onto_mannequin(side);
        const an::HandTake& take = *library().lib.find("Handle");
        an::ClipSource fingers;
        std::string error;
        bool found = false;
        for (std::size_t i = 0; i < library().bank.clips.size() && !found; ++i)
            if (library().bank.clips[i].name == take.clips[side == Side::Left ? 0 : 1]) found = an::clip_from_model(library().bank, i, fingers, error);
        JAGE_CHECK(found);
        float worst = 0, bend = 0;
        for (const std::uint32_t f : {0u, 40u, 74u, 120u, 200u}) {
            an::Pose sp = src.rest, dp = mannequin().rig.rest, sm, dm;
            for (const an::BoneCurves& b : fingers.bones) {
                const int i = src.find(b.bone);
                const float t = static_cast<float>(f) / 60;
                if (i >= 0 && b.has_r) sp[static_cast<std::size_t>(i)].r = an::qnormalize({b.r[0].evaluate(t), b.r[1].evaluate(t), b.r[2].evaluate(t), b.r[3].evaluate(t)});
            }
            an::retarget_hand(r, src, mannequin().rig, sp, dp, false);
            src.to_model(sp, sm);
            mannequin().rig.to_model(dp, dm);
            const an::Quat sh = sm[static_cast<std::size_t>(r.source.hand)].r, th = dm[static_cast<std::size_t>(r.target.hand)].r;
            const auto at = [](const an::Pose& m, int b) { return m[static_cast<std::size_t>(b)].t; };
            const auto angle = [](Vec3 a, Vec3 b) { return std::atan2(an::length(an::cross(a, b)), an::dot(a, b)); };
            for (std::size_t i = 0; i < an::kHandBones; ++i) {
                if (i % 3 == 2) continue;
                const Vec3 ds = an::qrotate(an::qconj(sh), an::normalize(an::sub(at(sm, r.source.bones[i + 1]), at(sm, r.source.bones[i]))));
                const Vec3 dd = an::qrotate(an::qconj(th), an::normalize(an::sub(at(dm, r.target.bones[i + 1]), at(dm, r.target.bones[i]))));
                worst = std::max(worst, angle(an::qrotate(r.align, ds), dd));
                if (i % 3 == 0) {
                    const Vec3 next = an::qrotate(an::qconj(th), an::normalize(an::sub(at(dm, r.target.bones[i + 2]), at(dm, r.target.bones[i + 1]))));
                    bend = std::max(bend, angle(dd, next));
                }
            }
        }
        std::printf("    %s: worst finger direction %.4f degrees, largest bend %.1f degrees\n", side == Side::Left ? "left" : "right", 57.29578 * static_cast<double>(worst), 57.29578 * static_cast<double>(bend));
        JAGE_CHECK(worst < 0.01f / 57.29578f && bend > 0.5f);
    }
}

JAGE_TEST(hands, a_hand_without_its_ring_or_little_finger_keeps_the_palm_the_other_fingers_give) {
    for (const Side side : {Side::Left, Side::Right}) {
        an::Skeleton src;
        JAGE_CHECK(source_rig(side, src));
        const an::Pose sp = take_pose(src, "Handle", side, 74);
        for (const std::vector<std::string>& gone : {std::vector<std::string>{"ring"}, std::vector<std::string>{"ring", "pinky"}}) {
            an::Skeleton dst = src;
            for (std::string& n : dst.names) for (const std::string& d : gone) if (n.starts_with(d + "_")) n = "gone_" + n;
            an::HandRig a, b;
            an::HandRetarget r;
            std::string error;
            const bool ok = an::hand_rig(src, nullptr, side, a, error) && an::hand_rig(dst, nullptr, side, b, error) && an::make_hand_retarget(a, b, r, error);
            if (!ok) std::printf("    %s\n", error.c_str());
            JAGE_CHECK(ok && b.missing.size() == 3 * gone.size());
            if (!ok) continue;
            an::Pose dp = dst.rest;
            an::retarget_hand(r, src, dst, sp, dp, false);
            float worst = 0;
            for (std::size_t i = 0; i < an::kHandBones; ++i)
                if (b.bones[i] >= 0) worst = std::max(worst, turn(dp[static_cast<std::size_t>(b.bones[i])].r, sp[static_cast<std::size_t>(a.bones[i])].r));
            std::printf("    %s without %s: the other fingers %.6f degrees off the library hand's, palm turned %.6f degrees\n", side == Side::Left ? "left" : "right", gone.size() == 1 ? "ring" : "ring and little", 57.29578 * static_cast<double>(worst), 57.29578 * static_cast<double>(an::qangle(r.align)));
            JAGE_CHECK(worst < 1e-4f && an::qangle(r.align) < 1e-4f);
        }
    }
}

JAGE_TEST(hands, the_finger_layer_plays_through_its_mask_with_its_events_at_30_50_and_60_hertz) {
    const an::ClipSource rail = bake("Rail", Side::Left);
    JAGE_CHECK(rail.events.size() == 6 && rail.markers.size() == 10 && rail.bones.size() == 15);
    const an::Clip clip = an::compress(rail, an::Compression{}, &mannequin().rig);
    const an::ClipBinding binding = an::bind_clip(clip, mannequin().rig);
    const int hand = bone("hand_l"), lower = bone("lowerarm_l"), meta = bone("index_metacarpal_l");
    an::Pose reference;
    for (const int hz : {30, 50, 60}) {
        Scene s;
        an::register_clip(2, clip);
        an::register_mask(3, an::hand_mask(Side::Left, false));
        register_graph(9, 1, {{2, 3}});
        s.w.get<an::Animator>(s.player)->graph.id = 9;
        const float dt = 1.0f / static_cast<float>(hz);
        float worst = 0, outside = 0, lock_at = -1;
        int locks = 0, fired = 0;
        for (int k = 1; k <= hz * 3; ++k) {
            (void)s.frame(s.player, dt);
            const an::Pose local = an::last_pose(s.w, s.player);
            const float t = std::min(static_cast<float>(k) * dt, rail.duration);
            reference = mannequin().rig.rest;
            an::sample(clip, binding, t, reference);
            for (const int b : {bone("index_01_l"), bone("index_02_l"), bone("index_03_l"), bone("thumb_02_l"), bone("pinky_03_l")}) worst = std::max(worst, turn(local[static_cast<std::size_t>(b)].r, reference[static_cast<std::size_t>(b)].r));
            for (const int b : {hand, lower, meta}) outside = std::max(outside, turn(local[static_cast<std::size_t>(b)].r, mannequin().rig.rest[static_cast<std::size_t>(b)].r));
            for (const an::AnimationEventRecord& e : s.w.get<an::AnimationEvents>(s.player)->events) {
                ++fired;
                if (jage::schema::intern_text(e.name) != "Lock") continue;
                ++locks;
                lock_at = static_cast<float>(k) * dt;
                JAGE_CHECK(e.int_value == 31 && jage::schema::intern_text(e.string_value) == "Rail");
            }
        }
        std::printf("    %d Hz: finger error %.6f degrees, bones outside the mask %.6f degrees, %d events, Lock at %.4f s\n", hz, 57.29578 * static_cast<double>(worst), 57.29578 * static_cast<double>(outside), fired, static_cast<double>(lock_at));
        JAGE_CHECK(worst < 1e-4f && outside < 1e-5f && locks == 1 && fired == 6);
        JAGE_CHECK(lock_at >= 74.0f / 60 && lock_at < 74.0f / 60 + dt + 1e-5f);
    }
}

JAGE_TEST(hands, a_takes_first_frame_event_arrives_as_its_layer_enters_and_on_each_loop) {
    for (const char* take : {"Toss", "BearWeight"}) {
        const an::ClipSource src = bake(take, Side::Left);
        JAGE_CHECK(!src.events.empty() && src.events[0].time == 0);
        if (src.events.empty()) continue;
        Scene s;
        an::register_clip(2, an::compress(src, an::Compression{}, &mannequin().rig));
        an::register_mask(3, an::hand_mask(Side::Left, false));
        register_graph(9, 1, {{2, 3}});
        s.w.get<an::Animator>(s.player)->graph.id = 9;
        constexpr int kTicks = 150;
        constexpr float dt = 1.0f / 30;
        int first = -1, count = 0;
        for (int k = 1; k <= kTicks; ++k) {
            (void)s.frame(s.player, dt);
            for (const an::AnimationEventRecord& e : s.w.get<an::AnimationEvents>(s.player)->events)
                if (jage::schema::intern_text(e.name) == src.events[0].name) { ++count; if (first < 0) first = k; }
        }
        const int want = src.settings.loop ? 1 + static_cast<int>(std::floor(static_cast<float>(kTicks) * dt / src.duration)) : 1;
        std::printf("    %s (%s): %s first in tick %d, %d times in %d ticks at 30 Hz, %d wanted\n", take, src.settings.loop ? "loop" : "once", src.events[0].name.c_str(), first, count, kTicks, want);
        JAGE_CHECK(first == 1 && count == want);
    }
}

JAGE_TEST(hands, hand_poses_follow_the_ik_grips_and_leave_hand_and_foot_contacts_as_they_are) {
    const char* takes[] = {"Handle", "Rail", "Line"};
    const std::uint32_t held[] = {74, 93, 85};
    const int hands[] = {bone("hand_l"), bone("hand_r")}, feet[] = {bone("foot_l"), bone("foot_r")};
    const int tips[] = {bone("index_03_l"), bone("index_03_r")}, knuckle = bone("index_01_r"), left_knuckle = bone("index_01_l");
    const int stretched = bone("index_02_r");
    const an::Clip rail = an::compress(bake("Rail", Side::Left), an::Compression{}, &mannequin().rig);
    for (std::size_t k = 0; k < 3; ++k) {
        Scene s;
        // the left hand's finger layer plays Rail under the IK on both actors; HandPose holds the take on the player
        an::register_clip(2, rail);
        an::register_mask(3, an::hand_mask(Side::Left, false));
        register_graph(9, 1, {{2, 3}});
        s.w.get<an::Animator>(s.player)->graph.id = 9;
        const an::Clip grip = an::compress(bake(takes[k], Side::Left), an::Compression{}, &mannequin().rig);
        an::register_clip(4, grip);
        an::register_clip(5, an::compress(bake(takes[k], Side::Right), an::Compression{}, &mannequin().rig));
        const ecs::Entity bare = s.actor(9);
        an::Pose rest;
        mannequin().rig.to_model(mannequin().rig.rest, rest);
        for (const ecs::Entity e : {s.player, bare}) {
            (void)s.w.add(e, ecs::type_id<an::FullBodyIk>());
            auto& ik = *s.w.get<an::FullBodyIk>(e);
            for (int side = 0; side < 2; ++side) {
                auto& g = ik.effectors.emplace_back();
                g.slot = side == 0 ? IkSlot::LeftHand : IkSlot::RightHand;
                g.position = an::add(rest[static_cast<std::size_t>(hands[side])].t, {0, .08f, .12f});
                g.blend_in = g.blend_out = 0.2f;
                auto& f = ik.effectors.emplace_back();
                f.slot = side == 0 ? IkSlot::LeftFoot : IkSlot::RightFoot;
                f.position = rest[static_cast<std::size_t>(feet[side])].t;
            }
        }
        (void)s.w.add(s.player, ecs::type_id<an::HandPose>());
        auto& hp = *s.w.get<an::HandPose>(s.player);
        for (int side = 0; side < 2; ++side) {
            an::HandGrip g;
            g.hand = side == 0 ? an::Hand::Left : an::Hand::Right;
            g.clip.id = side == 0 ? 4 : 5;
            g.time = static_cast<float>(held[k]) / 60;
            hp.hands.push_back(g);
        }
        constexpr float dt = 1.0f / 60;
        float hand_on = 0, hand_off = 0, foot_on = 0, foot_off = 0, apart = 0, half = 0, full = 0, layer = 0, held_off = 0, kept = 0;
        an::Pose on, off, want;
        const an::ClipBinding rail_bind = an::bind_clip(rail, mannequin().rig), grip_bind = an::bind_clip(grip, mannequin().rig);
        for (int f = 1; f <= 30; ++f) {
            an::tick_world(s.w, static_cast<double>(dt));
            an::present_world(s.w, 1, dt);
            mannequin().rig.to_model(an::last_pose(s.w, s.player), on);
            mannequin().rig.to_model(an::last_pose(s.w, bare), off);
            for (int side = 0; side < 2; ++side) {
                const Vec3 goal = s.w.get<an::FullBodyIk>(s.player)->effectors[static_cast<std::size_t>(side) * 2].position;
                const Vec3 foot = s.w.get<an::FullBodyIk>(s.player)->effectors[static_cast<std::size_t>(side) * 2 + 1].position;
                if (f >= 12) {
                    hand_on = std::max(hand_on, gap(on[static_cast<std::size_t>(hands[side])].t, goal));
                    hand_off = std::max(hand_off, gap(off[static_cast<std::size_t>(hands[side])].t, goal));
                    foot_on = std::max(foot_on, gap(on[static_cast<std::size_t>(feet[side])].t, foot));
                    foot_off = std::max(foot_off, gap(off[static_cast<std::size_t>(feet[side])].t, foot));
                }
                for (const int b : {hands[side], feet[side], bone("pelvis"), bone("head")}) apart = std::max(apart, gap(on[static_cast<std::size_t>(b)].t, off[static_cast<std::size_t>(b)].t) + turn(on[static_cast<std::size_t>(b)].r, off[static_cast<std::size_t>(b)].r));
            }
            const an::Pose local = an::last_pose(s.w, s.player), bare_local = an::last_pose(s.w, bare);
            const auto curl = turn(local[static_cast<std::size_t>(knuckle)].r, bare_local[static_cast<std::size_t>(knuckle)].r);
            if (f == 6) half = curl;
            if (f == 30) full = curl;
            want = mannequin().rig.rest;
            an::sample(rail, rail_bind, static_cast<float>(f) * dt, want);
            layer = std::max(layer, turn(bare_local[static_cast<std::size_t>(left_knuckle)].r, want[static_cast<std::size_t>(left_knuckle)].r));
            const an::Bone& x = local[static_cast<std::size_t>(stretched)];
            const Vec3 t = an::mul(mannequin().rig.rest[static_cast<std::size_t>(stretched)].t, kIdleStretch);
            kept = std::max(kept, gap(x.t, t) + std::abs(x.s.x - kIdleScale) + std::abs(x.s.y - kIdleScale) + std::abs(x.s.z - kIdleScale));
            if (f >= 13) {
                want = mannequin().rig.rest;
                an::sample(grip, grip_bind, static_cast<float>(held[k]) / 60, want);
                held_off = std::max(held_off, turn(local[static_cast<std::size_t>(left_knuckle)].r, want[static_cast<std::size_t>(left_knuckle)].r));
            }
        }
        std::printf("    %s: hand error %.4f mm on, %.4f mm off; foot %.4f mm on, %.4f mm off; body apart %.7f; index curl %.2f of %.2f degrees at the half fade\n", takes[k],
                    1000.0 * static_cast<double>(hand_on), 1000.0 * static_cast<double>(hand_off), 1000.0 * static_cast<double>(foot_on), 1000.0 * static_cast<double>(foot_off), static_cast<double>(apart),
                    57.29578 * static_cast<double>(half), 57.29578 * static_cast<double>(full));
        std::printf("    %s: the layer under IK off its clip %.6f degrees, the held grip over the layer %.6f degrees, the animated translation and scale kept within %.7f\n", takes[k],
                    57.29578 * static_cast<double>(layer), 57.29578 * static_cast<double>(held_off), static_cast<double>(kept));
        JAGE_CHECK(apart < 1e-6f && std::abs(hand_on - hand_off) < 1e-6f && std::abs(foot_on - foot_off) < 1e-6f);
        JAGE_CHECK(full > 0.1f && half > 0.4f * full && half < 0.6f * full);
        JAGE_CHECK(layer < 1e-4f && held_off < 1e-4f && kept < 1e-6f);
        JAGE_CHECK(gap(on[static_cast<std::size_t>(tips[0])].t, off[static_cast<std::size_t>(tips[0])].t) > 0.005f && gap(on[static_cast<std::size_t>(tips[1])].t, off[static_cast<std::size_t>(tips[1])].t) > 0.005f);
        // the grip lets go: the fingers fade with the IK effector's blend out
        for (auto& g : s.w.get<an::FullBodyIk>(s.player)->effectors) if (g.slot == IkSlot::LeftHand || g.slot == IkSlot::RightHand) g.active = false;
        for (auto& g : s.w.get<an::FullBodyIk>(bare)->effectors) if (g.slot == IkSlot::LeftHand || g.slot == IkSlot::RightHand) g.active = false;
        float left = 0;
        for (int f = 1; f <= 13; ++f) {
            an::tick_world(s.w, static_cast<double>(dt));
            an::present_world(s.w, 1, dt);
            left = turn(an::last_pose(s.w, s.player)[static_cast<std::size_t>(knuckle)].r, an::last_pose(s.w, bare)[static_cast<std::size_t>(knuckle)].r);
        }
        JAGE_CHECK(left < 1e-5f);
    }
}

JAGE_TEST(hands, a_reduced_lod_tier_blends_the_held_fingers_with_the_body_and_lets_go_within_two_periods) {
    const an::ClipSource layer = bake("BearWeight", Side::Left);
    JAGE_CHECK(!layer.events.empty() && layer.events[0].time == 0 && layer.settings.loop);
    if (layer.events.empty()) return;
    Scene s;
    an::register_clip(2, an::compress(layer, an::Compression{}, &mannequin().rig));
    an::register_mask(3, an::hand_mask(Side::Left, false));
    register_graph(9, 1, {{2, 3}});
    const an::Clip handle = an::compress(bake("Handle", Side::Left), an::Compression{}, &mannequin().rig);
    an::register_clip(4, handle);
    s.w.get<an::Animator>(s.player)->graph.id = 9;
    // the reference poses every frame as the local player, the player at its close tier every third frame
    const ecs::Entity reference = s.actor(9);
    const auto settings = s.w.create<an::AnimationBudget>();
    s.w.get<an::AnimationBudget>(settings)->local_player.id = reference.id();
    constexpr int kPeriod = 3;
    an::AnimationLod lod;
    lod.close.period = kPeriod;
    JAGE_CHECK(s.w.set(s.player, lod));
    const int hand = bone("hand_l"), knuckle = bone("index_01_l");
    an::Pose rest;
    mannequin().rig.to_model(mannequin().rig.rest, rest);
    const Vec3 base = an::add(rest[static_cast<std::size_t>(hand)].t, {0, .08f, .12f});
    for (const ecs::Entity e : {s.player, reference}) {
        (void)s.w.add(e, ecs::type_id<an::FullBodyIk>());
        auto& g = s.w.get<an::FullBodyIk>(e)->effectors.emplace_back();
        g.slot = IkSlot::LeftHand;
        g.blend_in = g.blend_out = 0.2f;
        (void)s.w.add(e, ecs::type_id<an::HandPose>());
        an::HandGrip grip;
        grip.hand = an::Hand::Left;
        grip.clip.id = 4;
        s.w.get<an::HandPose>(e)->hands.push_back(grip);
    }
    constexpr float dt = 1.0f / 60;
    constexpr int kFrames = 180, kRelease = 90;
    const an::ClipBinding handle_bind = an::bind_clip(handle, mannequin().rig);
    std::vector<int> chain;
    for (int b = knuckle; b >= 0; b = mannequin().rig.parents[static_cast<std::size_t>(b)]) chain.push_back(b);
    std::vector<an::Quat> layer_knuckle(kFrames + 1);
    std::vector<an::Pose> pair;
    an::Pose before, from, want;
    float blend_off = 0, held_off = 0, released_off = 0, apart = 0, step_lod = 0, step_full = 0;
    int start = -1, pairs = 0, let_go = -1, player_events = 0, reference_events = 0, first = -1;
    an::Quat last_lod{}, last_full{};
    for (int f = 1; f <= kFrames; ++f) {
        for (const ecs::Entity e : {s.player, reference}) {
            s.w.get<an::FullBodyIk>(e)->effectors[0].position = an::add(base, {0, 0, .05f * std::sin(.3f * static_cast<float>(f))});
            s.w.get<an::HandPose>(e)->hands[0].time = static_cast<float>(f) * dt;
        }
        if (f == kRelease) for (const ecs::Entity e : {s.player, reference}) s.w.get<an::HandPose>(e)->hands.clear();
        an::tick_world(s.w, static_cast<double>(dt));
        an::present_world(s.w, 1, dt);
        for (const an::AnimationEventRecord& e : s.w.get<an::AnimationEvents>(s.player)->events)
            if (jage::schema::intern_text(e.name) == layer.events[0].name) { ++player_events; if (first < 0) first = f; }
        for (const an::AnimationEventRecord& e : s.w.get<an::AnimationEvents>(reference)->events)
            if (jage::schema::intern_text(e.name) == layer.events[0].name) ++reference_events;
        const an::Pose shown = an::last_pose(s.w, s.player), full = an::last_pose(s.w, reference);
        layer_knuckle[static_cast<std::size_t>(f)] = full[static_cast<std::size_t>(knuckle)].r;
        if (an::stats().evaluated == 2 && f > 2 * kPeriod) {
            from = before;
            start = f;
            pair.clear();
        }
        if (start > 0) pair.push_back(shown);
        // the pair's last display is the new sample; every display of the pair blends the previous display towards it
        if (start > 0 && static_cast<int>(pair.size()) == kPeriod) {
            ++pairs;
            for (int k = 0; k < kPeriod; ++k) {
                an::blend(want, from, shown, static_cast<float>(k + 1) / static_cast<float>(kPeriod));
                for (const int b : chain) blend_off = std::max(blend_off, turn(pair[static_cast<std::size_t>(k)][static_cast<std::size_t>(b)].r, want[static_cast<std::size_t>(b)].r));
            }
            an::Pose grip = mannequin().rig.rest;
            an::sample(handle, handle_bind, static_cast<float>(start) * dt, grip);
            const float off = turn(shown[static_cast<std::size_t>(knuckle)].r, grip[static_cast<std::size_t>(knuckle)].r);
            if (start >= 15 && start < kRelease) held_off = std::max(held_off, off);
            if (start >= kRelease) {
                apart = std::max(apart, off);
                released_off = std::max(released_off, turn(shown[static_cast<std::size_t>(knuckle)].r, layer_knuckle[static_cast<std::size_t>(start)]));
                if (let_go < 0) let_go = f - kRelease;
            }
            start = -1;
        }
        const an::Quat q = shown[static_cast<std::size_t>(knuckle)].r, r = full[static_cast<std::size_t>(knuckle)].r;
        if (f > 2 * kPeriod) {
            step_lod = std::max(step_lod, turn(last_lod, q));
            step_full = std::max(step_full, turn(last_full, r));
        }
        last_lod = q;
        last_full = r;
        before = shown;
    }
    const int want_events = 1 + static_cast<int>(std::floor(static_cast<float>(kFrames) * dt / layer.duration));
    std::printf("    period %d: %d blend pairs, the knuckle-to-root chain off its blend %.6f degrees, the held grip off Handle %.6f degrees; released: on the layer within %.6f degrees, up to %.2f degrees from the grip, %d frames after the release\n", kPeriod, pairs,
                57.29578 * static_cast<double>(blend_off), 57.29578 * static_cast<double>(held_off), 57.29578 * static_cast<double>(released_off), 57.29578 * static_cast<double>(apart), let_go);
    std::printf("    largest knuckle step per frame %.3f degrees at the period, %.3f at full rate; %s %d times on the player, %d on the reference, first in frame %d, %d wanted\n",
                57.29578 * static_cast<double>(step_lod), 57.29578 * static_cast<double>(step_full), layer.events[0].name.c_str(), player_events, reference_events, first, want_events);
    JAGE_CHECK(pairs >= 20 && blend_off < 1e-4f && held_off < 1e-4f);
    JAGE_CHECK(let_go >= 0 && let_go <= 2 * kPeriod && released_off < 1e-4f && apart > 0.05f);
    JAGE_CHECK(step_lod < 0.5f * step_full);
    JAGE_CHECK(first == 1 && player_events == want_events && reference_events == want_events);
}

namespace {
struct Warnings {
    std::mutex lock;
    std::vector<std::string> lines;
};
}  // namespace

JAGE_TEST(hands, a_second_grip_on_one_hand_is_left_out_with_a_warning) {
    Scene s;
    register_graph(1, 1, {});
    const an::Clip handle = an::compress(bake("Handle", Side::Left), an::Compression{}, &mannequin().rig);
    an::register_clip(4, handle);
    an::register_clip(5, an::compress(bake("Rail", Side::Left), an::Compression{}, &mannequin().rig));
    (void)s.w.add(s.player, ecs::type_id<an::HandPose>());
    auto& hp = *s.w.get<an::HandPose>(s.player);
    for (const std::uint64_t clip : {4u, 5u}) {
        an::HandGrip g;
        g.hand = an::Hand::Left;
        g.clip.id = clip;
        g.time = 74.0f / 60;
        g.follow_ik = false;
        hp.hands.push_back(g);
    }
    Warnings cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity != jage::core::Severity::Warning || d.subsystem != "animation") return;
        auto& c = *static_cast<Warnings*>(u);
        const std::lock_guard<std::mutex> hold(c.lock);
        c.lines.emplace_back(d.message);
    }, &cap);
    for (int f = 0; f < 3; ++f) (void)s.frame(s.player, 1.0f / 60);
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    an::Pose want = mannequin().rig.rest;
    an::sample(handle, an::bind_clip(handle, mannequin().rig), 74.0f / 60, want);
    const int knuckle = bone("index_01_l");
    const float off = turn(an::last_pose(s.w, s.player)[static_cast<std::size_t>(knuckle)].r, want[static_cast<std::size_t>(knuckle)].r);
    const auto second = std::count_if(cap.lines.begin(), cap.lines.end(), [](const std::string& l) { return l.find("second grip on the left hand") != std::string::npos; });
    std::printf("    %zu warnings, %d about the second grip; the first grip's index %.6f degrees off\n", cap.lines.size(), static_cast<int>(second), 57.29578 * static_cast<double>(off));
    JAGE_CHECK(second == 1 && off < 1e-4f);
}

JAGE_TEST(hands, an_object_path_drives_the_props_attachment_in_the_hand_bones_frame) {
    for (const Side side : {Side::Left, Side::Right}) {
        Scene s;
        const an::ClipSource toss = bake("Toss", side, "Prop");
        JAGE_CHECK(toss.properties.size() == 7 && toss.properties[0].path == "Prop:Attachment.position.x");
        an::register_clip(6, an::compress(toss, an::Compression{}, &mannequin().rig));
        register_graph(7, 1, {{6, 0}});
        s.w.get<an::Animator>(s.player)->graph.id = 7;
        const auto prop = s.w.create<an::Attachment, sc::EntityName, sc::Transform, sc::LocalToWorld>();
        s.w.get<sc::EntityName>(prop)->name = jage::schema::intern("Prop");
        s.w.get<an::Attachment>(prop)->character.id = s.player.id();
        s.w.get<an::Attachment>(prop)->bone = jage::schema::intern(side == Side::Left ? "hand_l" : "hand_r");
        JAGE_CHECK(ecs::set_parent(s.w, prop, s.player));
        const an::HandRetarget r = onto_mannequin(side);
        const an::HandProp& path = *library().lib.find("Toss")->prop;
        float worst = 0, travel = 0;
        constexpr float dt = 1.0f / 60;
        Vec3 first{};
        for (int k = 1; k <= 140; ++k) {
            (void)s.frame(s.player, dt);
            const an::Bone want = an::hand_prop_pose(r, path, static_cast<float>(k));
            const auto& at = *s.w.get<an::Attachment>(prop);
            const Vec3 got{at.position.x, at.position.y, at.position.z};
            if (k == 1) first = got;
            travel = std::max(travel, gap(got, first));
            worst = std::max(worst, gap(got, want.t) + turn(an::Quat{at.rotation.x, at.rotation.y, at.rotation.z, at.rotation.w}, want.r));
        }
        std::printf("    %s: prop path error %.6f, travel %.1f mm\n", side == Side::Left ? "left" : "right", static_cast<double>(worst), 1000.0 * static_cast<double>(travel));
        JAGE_CHECK(worst < 2e-4f && travel > 0.02f);
    }
}

JAGE_TEST(hands, a_props_euler_angles_turn_in_the_three_js_order_zyx) {
    const an::HandTake* t = library().lib.find("Stylus");
    JAGE_CHECK(t != nullptr && t->prop && t->prop->rotation.x != 0 && t->prop->rotation.z != 0);
    if (t == nullptr || !t->prop) return;
    const an::HandProp& prop = *t->prop;
    const an::Bone got = an::hand_prop_pose(an::HandRetarget{}, prop, 0);
    const float row[3] = {prop.path.empty() ? 0 : prop.path[0][3], prop.path.empty() ? 0 : prop.path[0][4], prop.path.empty() ? 0 : prop.path[0][5]};
    const float x = (prop.rotation.x + row[0]) * 0.017453293f, y = (prop.rotation.y + row[1]) * 0.017453293f, z = (prop.rotation.z + row[2]) * 0.017453293f;
    const float cx = std::cos(x), sx = std::sin(x), cy = std::cos(y), sy = std::sin(y), cz = std::cos(z), sz = std::sin(z);
    // the matrix Rz * Ry * Rx, written out
    const float m[3][3] = {{cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx}, {sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx}, {-sy, cy * sx, cy * cx}};
    float worst = 0;
    for (int c = 0; c < 3; ++c) {
        const Vec3 axis{c == 0 ? 1.0f : 0.0f, c == 1 ? 1.0f : 0.0f, c == 2 ? 1.0f : 0.0f};
        worst = std::max(worst, gap(an::qrotate(got.r, axis), Vec3{m[0][c], m[1][c], m[2][c]}));
    }
    std::printf("    Stylus at (%.0f, %.0f, %.0f) degrees: %.7f off the matrix Rz Ry Rx\n", static_cast<double>(prop.rotation.x + row[0]), static_cast<double>(prop.rotation.y + row[1]), static_cast<double>(prop.rotation.z + row[2]), static_cast<double>(worst));
    JAGE_CHECK(worst < 1e-5f);
}

JAGE_TEST(hands, an_import_writes_clips_masks_and_the_notice_a_game_ships) {
    jage::test::TempDir dir("hand-import");
    an::HandImport req;
    req.library = JAGE_HANDCRAFT_DIR;
    req.out_folder = p::join(dir.path(), "hands");
    req.avatar = &mannequin().avatar;
    req.target = mannequin().rig;
    req.takes = {"Handle", "Toss"};
    req.prop = "Prop";
    an::HandImportResult res;
    std::string error;
    JAGE_CHECK(an::import_hand_library(req, res, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(res.clips == 4 && res.files.size() == 7 && res.missing.empty() && res.hands[0] == "hand_l" && res.hands[1] == "hand_r");
    std::string notice;
    JAGE_CHECK(p::read_text(p::join(req.out_folder, "Handcraft-LICENSE.txt"), notice) && notice.find("MIT License") != std::string::npos && notice.find("Kevin Ngo") != std::string::npos);
    jage::core::json::Value v;
    an::ClipSource clip;
    JAGE_CHECK(an::load_json_file(p::join(req.out_folder, "Toss_r.clip.json"), v, error) && an::clip_from_json(v, clip, error));
    JAGE_CHECK(clip.bones.size() == 15 && clip.events.size() == 5 && clip.markers.size() == 10 && clip.properties.size() == 7 && clip.sample_rate == 60);
    // a fixed prop's path is the hand's way to it in the world, no Attachment curve
    an::ClipSource handle;
    JAGE_CHECK(an::load_json_file(p::join(req.out_folder, "Handle_l.clip.json"), v, error) && an::clip_from_json(v, handle, error) && handle.properties.empty());
    std::string toss_text, handle_text;
    JAGE_CHECK(p::read_text(p::join(req.out_folder, "Toss_r.clip.json"), toss_text) && p::read_text(p::join(req.out_folder, "Handle_l.clip.json"), handle_text));
    std::printf("    Toss_r.clip.json %zu bytes, Handle_l.clip.json %zu bytes\n", toss_text.size(), handle_text.size());
    an::AvatarMask mask;
    JAGE_CHECK(an::load_json_file(p::join(req.out_folder, "hands_l.avatarmask.json"), v, error) && an::mask_from_json(v, mask, error) && mask.slots.size() == 15);
    req.takes = {"Nothing"};
    JAGE_CHECK(!an::import_hand_library(req, res, error) && error.find("Nothing") != std::string::npos);
}

// Bug: a take's id went into its clip's file name as the library wrote it, so an id with "../" wrote beside the project.
JAGE_TEST(hands, a_take_whose_id_is_no_file_name_is_refused_and_nothing_is_written) {
    jage::test::TempDir dir("hand-import-id");
    const std::string from = dir.child("library"), out = dir.child("game/assets/hands");
    JAGE_CHECK(p::create_directories(from) && p::create_directories(dir.child("game/assets")));
    for (const char* f : {"catalog.json", "bindings.json", "objects.json", "hands.glb", "LICENSE"}) {
        std::vector<std::uint8_t> bytes;
        const bool copied = p::read_file(p::join(JAGE_HANDCRAFT_DIR, f), bytes) && p::write_file(p::join(from, f), bytes);
        if (!copied) std::printf("    cannot copy %s of %s\n", f, JAGE_HANDCRAFT_DIR);
        JAGE_CHECK(copied);
    }
    std::string error;
    jage::core::json::Value catalog;
    JAGE_CHECK(an::load_json_file(p::join(from, "catalog.json"), catalog, error) && catalog.find("takes") != nullptr && !catalog.find("takes")->as_array().empty());
    for (const std::string id : {"../../../escaped", "sub/Rail", "sub\\Rail", "C:Rail", "Rail?"}) {
        catalog.find("takes")->as_array().front().set("id", jage::core::json::Value(id));
        JAGE_CHECK(p::write_text(p::join(from, "catalog.json"), jage::core::json::write(catalog)));
        an::HandImport req;
        req.library = from;
        req.out_folder = out;
        req.avatar = &mannequin().avatar;
        req.target = mannequin().rig;
        req.takes = {id};
        an::HandImportResult res;
        const bool imported = an::import_hand_library(req, res, error);
        if (imported) std::printf("    imported the take %s\n", id.c_str());
        JAGE_CHECK(!imported && error.find("catalog.json: take " + p::detail::quoted(id)) != std::string::npos && error.find(p::detail::quoted(id + "_l.clip.json")) != std::string::npos);
        JAGE_CHECK(!p::exists(dir.child("escaped_l.clip.json")) && !p::exists(out));
    }
}

JAGE_TEST(hands, the_cost_of_the_finger_pose_per_character) {
    Scene s;
    register_graph(1, 1, {});
    an::register_clip(4, an::compress(bake("Handle", Side::Left), an::Compression{}, &mannequin().rig));
    an::register_clip(5, an::compress(bake("Handle", Side::Right), an::Compression{}, &mannequin().rig));
    constexpr int kCharacters = 32, kFrames = 120;
    std::vector<ecs::Entity> crowd{s.player};
    for (int i = 1; i < kCharacters; ++i) crowd.push_back(s.actor(1));
    an::Pose rest;
    mannequin().rig.to_model(mannequin().rig.rest, rest);
    for (const ecs::Entity e : crowd) {
        (void)s.w.add(e, ecs::type_id<an::FullBodyIk>());
        auto& ik = *s.w.get<an::FullBodyIk>(e);
        for (int side = 0; side < 2; ++side) {
            auto& g = ik.effectors.emplace_back();
            g.slot = side == 0 ? IkSlot::LeftHand : IkSlot::RightHand;
            g.position = an::add(rest[static_cast<std::size_t>(bone(side == 0 ? "hand_l" : "hand_r"))].t, {0, .08f, .12f});
        }
    }
    for (const ecs::Entity e : crowd) {
        (void)s.w.add(e, ecs::type_id<an::HandPose>());
        auto& hp = *s.w.get<an::HandPose>(e);
        for (int side = 0; side < 2; ++side) {
            an::HandGrip g;
            g.hand = side == 0 ? an::Hand::Left : an::Hand::Right;
            g.clip.id = side == 0 ? 4 : 5;
            g.time = 74.0f / 60;
            hp.hands.push_back(g);
        }
    }
    // alternate frames with and without the finger pose, so a shared host's load falls on both alike
    std::vector<double> on, off;
    for (int f = 0; f < kFrames + 20; ++f) {
        const bool hands = f % 2 == 1;
        for (const ecs::Entity e : crowd) s.w.get<an::HandPose>(e)->enabled = hands;
        an::tick_world(s.w, 1.0 / 60);
        const auto start = std::chrono::steady_clock::now();
        an::present_world(s.w, 1, 1.0f / 60);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / kCharacters;
        if (f >= 20) (hands ? on : off).push_back(us);
    }
    const auto median = [](std::vector<double>& v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    const double with = median(on), without = median(off);
    std::printf("    %d characters, median of %zu frames each: %.3f us per character with full-body IK, %.3f us with both hands posed, the finger pose %.3f us\n", kCharacters, on.size(), without, with, with - without);
    JAGE_CHECK(on.size() == off.size() && !on.empty());
}
