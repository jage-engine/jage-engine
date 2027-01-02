#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "../src/internal.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/clip_solve.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/bounds.hpp"
#include "jage/core/command.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace an = jage::animation;

namespace {

an::Skeleton chain_rig() {
    an::Skeleton s;
    s.names = {"root", "upper", "lower", "tip"};
    s.parents = {-1, 0, 1, 2};
    s.rest = {an::Bone{}, an::Bone{{0, 1, 0}, {}, {1, 1, 1}}, an::Bone{{0, -0.5f, 0}, {}, {1, 1, 1}}, an::Bone{{0, -0.5f, 0}, {}, {1, 1, 1}}};
    return s;
}

}  // namespace

namespace {
// A project holding `gltf` as props/scene.gltf beside the fixture's scene.bin, with its clip Wave in the manifest.
jage::test::TempDir clip_project(const char* tag, const std::string& gltf, std::uint64_t& wave) {
    namespace p = jage::platform;
    jage::test::TempDir root_dir(tag, false);
    const std::string& root = root_dir.path();
    std::vector<std::uint8_t> bin;
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")) && p::read_file(JAGE_ASSETS_MODEL_FIXTURES "/scene.bin", bin));
    JAGE_CHECK(p::write_text(p::join(root, "assets/props/scene.gltf"), gltf) && p::write_file(p::join(root, "assets/props/scene.bin"), bin));
    const jage::assets::AssetId clip = jage::assets::AssetId::sub(jage::assets::AssetId::parse("c11b0000000000a2"), "clip:Wave");
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "c11b0000000000a2", "path": "props/scene.gltf", "licence": "proprietary", "settings": {}, "subassets": [{"name": "clip:Wave", "id": ")" + clip.str() + R"("}]}]})"));
    wave = clip.value;
    return root_dir;
}
std::string fixture_gltf() {
    std::string text;
    JAGE_CHECK(jage::platform::read_text(JAGE_ASSETS_MODEL_FIXTURES "/scene.gltf", text));
    return text;
}
// The first key of the root's translation in the fixture's clip; it lies at byte 10572 of its buffer.
bool first_translation_x(const jage::assets::Model& m, float& out_x) {
    if (m.clips.empty()) return false;
    for (const jage::assets::AnimationChannel& ch : m.clips[0].channels)
        if (ch.node == 3 && ch.path == jage::assets::AnimationChannel::Path::Translation && !ch.values.empty()) { out_x = ch.values[0]; return true; }
    return false;
}
}  // namespace

namespace {
// a body with its hips `hips` metres up, under a root bone or as the rig's first bone
an::Avatar walker(const char* name, float hips, bool root, const char* hips_bone, const char* spine_bone) {
    an::Avatar a;
    a.name = name, a.profile = "humanoid", a.height = hips;
    const auto at = [](float y) { return an::Bone{{0, y, 0}, {}, {1, 1, 1}}; };
    if (root) a.skeleton.names = {"root"}, a.skeleton.parents = {-1}, a.skeleton.rest = {an::Bone{}};
    const int first = root ? 0 : -1;
    for (const auto& [bone, parent, y] : {std::tuple{hips_bone, first, hips}, std::tuple{spine_bone, first + 1, 0.2f * hips}}) a.skeleton.names.emplace_back(bone), a.skeleton.parents.push_back(parent), a.skeleton.rest.push_back(at(y));
    a.map = {{"Hips", hips_bone}, {"Spine", spine_bone}};
    return a;
}
// one second in which `mover` goes `way` metres along z and the hips nod, to end as they began or bent
an::ClipSource way_of(const char* mover, float way, bool loop) {
    an::ClipSource src;
    src.name = "Walk", src.duration = 1, src.sample_rate = 30, src.settings.loop = loop;
    an::BoneCurves moves, nods;
    moves.bone = mover, moves.has_t = true, nods.bone = "Hips", nods.has_r = true;
    const float start = std::string_view(mover) == "Hips" ? 1.0f : 0.0f;
    for (const float t : {0.0f, 0.5f, 1.0f}) {
        const an::Quat q = an::qaxis_angle({1, 0, 0}, 0.2f * (loop ? std::min(t, 1 - t) : t));
        const float at[3] = {0, start, way * t}, r[4] = {q.x, q.y, q.z, q.w};
        for (int c = 0; c < 3; ++c) moves.t[c].keys.push_back({t, at[c], c == 2 ? way : 0, c == 2 ? way : 0, false});
        for (int c = 0; c < 4; ++c) nods.r[c].keys.push_back({t, r[c], 0, 0, false});
    }
    src.bones = {moves, nods};
    return src;
}
}  // namespace

// A bake keeps the way of a clip, also of a loop, whose last frame is the end of the way and not the start of the next round.
JAGE_TEST(clips, a_retargeted_clip_goes_as_far_as_its_source) {
    const an::Avatar source = walker("tall", 1, true, "Hips", "Spine"), target = walker("small", 0.5f, true, "pelvis", "spine_01");
    for (const float way : {2.0f, 0.0f}) for (const bool loop : {true, false}) {
        const an::Clip clip = an::compress(way_of("root", way, loop), {}, &source.skeleton);
        const an::ClipSource track = an::bake_retargeted(clip, source, target);
        const an::Clip baked = an::compress(track, {}, &target.skeleton);
        const auto goes = [](const an::Clip& c, float from, float to) { return an::root_motion(c, from, to).position; };
        const an::Vec3 whole = goes(baked, 0, 1), half = goes(baked, 0, 0.5f), rest = goes(baked, 0.5f, 1);
        std::printf("    %s of %.0f m: the baked one goes %.4f m, %.4f m in its first half, on %s\n", loop ? "a loop" : "a take", static_cast<double>(goes(clip, 0, 1).z), static_cast<double>(whole.z), static_cast<double>(half.z), baked.root_bone.c_str());
        JAGE_CHECK(track.settings.loop == loop && baked.root_bone == "root" && std::abs(goes(clip, 0, 1).z - way) < 1e-3f);
        for (const auto& [part, share] : {std::pair{whole, 1.0f}, std::pair{half, 0.5f}, std::pair{rest, 0.5f}})
            JAGE_CHECK(std::abs(part.z - 0.5f * way * share) < 1e-3f && std::abs(part.x) < 1e-3f && std::abs(part.y) < 1e-3f);
    }
    // hips that are the rig's first bone: every frame is the retargeted pose of the source's
    const an::Avatar bare = walker("bare", 1, false, "Hips", "Spine"), small = walker("small", 0.5f, false, "pelvis", "spine_01");
    const an::Clip clip = an::compress(way_of("Hips", 2, false), {}, &bare.skeleton);
    const an::ClipSource track = an::bake_retargeted(clip, bare, small);
    const an::Retarget r = an::make_retarget(bare, small);
    const an::ClipBinding binding = an::bind_clip(clip, bare.skeleton);
    JAGE_CHECK(track.bones.size() == 2 && track.bones[0].bone == "pelvis" && track.bones[0].t[2].keys.size() == clip.frames);
    for (std::size_t f = 0; f < track.bones[0].t[2].keys.size(); ++f) {
        an::Pose from = bare.skeleton.rest, to;
        an::sample(clip, binding, track.bones[0].t[2].keys[f].time, from);
        an::retarget(r, bare.skeleton, small.skeleton, from, to);
        JAGE_CHECK(track.bones[0].t[1].keys[f].value == to[0].t.y && track.bones[0].t[2].keys[f].value == to[0].t.z);
    }
}

// A bake goes ahead and turns as its source does also on a rig whose top bone rests turned: the way and the turn lie on that bone, and every frame is the retargeted pose.
JAGE_TEST(clips, a_retargeted_clip_goes_ahead_on_a_rig_whose_top_bone_rests_turned) {
    const an::Avatar source = walker("tall", 1, true, "Hips", "Spine");
    an::ClipSource walk = way_of("root", 2, false);
    walk.bones[0].has_r = true;
    for (const float t : {0.0f, 0.5f, 1.0f}) {
        const an::Quat q = an::qaxis_angle({0, 1, 0}, 1.5f * t);
        const float r[4] = {q.x, q.y, q.z, q.w};
        for (int c = 0; c < 4; ++c) walk.bones[0].r[c].keys.push_back({t, r[c], 0, 0, false});
    }
    const an::Clip clip = an::compress(walk, {}, &source.skeleton);
    const an::ClipBinding from = an::bind_clip(clip, source.skeleton);
    for (const an::Vec3 axis : {an::Vec3{1, 0, 0}, an::Vec3{0, 1, 0}, an::Vec3{0, 0, 1}}) for (const float degrees : {-90.0f, 90.0f}) {
        an::Avatar target = walker("small", 0.5f, true, "pelvis", "spine_01");
        an::Pose& rest = target.skeleton.rest;
        rest[0] = {{0.1f, 0, 0}, an::qaxis_angle(axis, degrees * 0.01745329252f), {1, 1, 1}};
        rest[1] = an::compose(an::inverse(rest[0]), rest[1]);
        const an::Clip baked = an::compress(an::bake_retargeted(clip, source, target), {}, &target.skeleton);
        const an::ClipBinding to = an::bind_clip(baked, target.skeleton);
        const an::Retarget r = an::make_retarget(source, target);
        const an::RootDelta wants = an::root_motion(clip, 0, 1), goes = an::root_motion(baked, 0, 1);
        float off = 0, turned = 0;
        for (const float t : {0.0f, 0.3f, 0.7f, 1.0f}) {
            an::Pose there = source.skeleton.rest, wanted, held = rest, drawn;
            an::sample(clip, from, t, there);
            an::retarget(r, source.skeleton, target.skeleton, there, wanted);
            an::sample(baked, to, t, held);
            target.skeleton.to_model(wanted, drawn);
            wanted = drawn;
            target.skeleton.to_model(held, drawn);
            for (const std::size_t bone : {1u, 2u}) off = std::max(off, an::length(an::sub(wanted[bone].t, drawn[bone].t))), turned = std::max(turned, an::qangle(an::qmul(wanted[bone].r, an::qconj(drawn[bone].r))));
        }
        std::printf("    a top bone at %.0f degrees about %s goes %.3f %.3f %.3f m and turns %.3f; the hips and the spine stand %.4f m and %.4f off\n", static_cast<double>(degrees), axis.x > 0 ? "x" : axis.y > 0 ? "y" : "z",
                    static_cast<double>(goes.position.x), static_cast<double>(goes.position.y), static_cast<double>(goes.position.z), static_cast<double>(an::qangle(goes.rotation)), static_cast<double>(off), static_cast<double>(turned));
        JAGE_CHECK(an::length(an::sub(goes.position, an::mul(wants.position, 0.5f))) < 2e-3f && an::qangle(an::qmul(goes.rotation, an::qconj(wants.rotation))) < 2e-3f);
        JAGE_CHECK(off < 2e-3f && turned < 5e-3f);
    }
}

// Between two rigs whose root bone is a slot of the profile too: the top bone alone carries the way, whatever stands between it and the hips, and a body whose root starts beside the origin turns about that root.
JAGE_TEST(clips, a_retargeted_clip_goes_as_far_between_rigs_whose_root_is_mapped) {
    constexpr float kTurn = 1.5f, kAside = 0.3f;
    const auto rig = [](float height, bool above, float degrees) {
        an::Avatar a = walker("rig", height, true, "pelvis", "spine");
        a.profile = "humanoid-24", a.map = {{"root", "root"}, {"pelvis", "pelvis"}, {"spine", "spine"}};
        an::Pose& rest = a.skeleton.rest;
        rest[0].r = an::qaxis_angle({1, 0, 0}, degrees * 0.01745329252f);
        rest[1] = an::compose(an::inverse(rest[0]), rest[1]);
        if (above) {
            a.skeleton.names.insert(a.skeleton.names.begin(), "rig"), rest.insert(rest.begin(), an::Bone{});
            a.skeleton.parents = {-1, 0, 1, 2};
        }
        return a;
    };
    const an::Avatar source = rig(1, true, 0);
    for (const bool by_path : {false, true}) {
        an::ClipSource walk = way_of(by_path ? "rig/root" : "root", 2, false);
        walk.bones[1].bone = "pelvis", walk.bones[0].has_r = true;
        for (an::CurveKey& key : walk.bones[0].t[0].keys) key.value = kAside;
        for (const float t : {0.0f, 0.5f, 1.0f}) {
            const an::Quat q = an::qaxis_angle({0, 1, 0}, kTurn * t);
            const float r[4] = {q.x, q.y, q.z, q.w};
            for (int c = 0; c < 4; ++c) walk.bones[0].r[c].keys.push_back({t, r[c], 0, 0, false});
        }
        const an::Clip clip = an::compress(walk, {}, &source.skeleton);
        const an::ClipBinding from = an::bind_clip(clip, source.skeleton);
        for (const bool above : {true, false}) for (const float degrees : {0.0f, -90.0f}) {
            const an::Avatar target = rig(0.5f, above, degrees);
            const an::Clip baked = an::compress(an::bake_retargeted(clip, source, target), {}, &target.skeleton);
            const an::ClipBinding to = an::bind_clip(baked, target.skeleton);
            const an::Retarget r = an::make_retarget(source, target);
            const an::RootDelta goes = an::root_motion(baked, 0, 1);
            const auto hips = static_cast<std::size_t>(target.skeleton.find("pelvis"));
            float off = 0, turned = 0, wanders = 0;
            for (const float t : {0.0f, 0.3f, 0.7f, 1.0f}) {
                an::Pose there = source.skeleton.rest, wanted, held = target.skeleton.rest, drawn;
                an::sample(clip, from, t, there);
                an::retarget(r, source.skeleton, target.skeleton, there, wanted);
                an::sample(baked, to, t, held);
                target.skeleton.to_model(wanted, drawn);
                wanted = drawn;
                target.skeleton.to_model(held, drawn);
                for (const std::size_t bone : {hips, hips + 1}) off = std::max(off, an::length(an::sub(wanted[bone].t, drawn[bone].t))), turned = std::max(turned, an::qangle(an::qmul(wanted[bone].r, an::qconj(drawn[bone].r))));
                // over its root the body stands where the source's does
                wanders = std::max(wanders, std::hypot(drawn[hips].t.x - drawn[0].t.x, drawn[hips].t.z - drawn[0].t.z));
            }
            std::printf("    a root%s%s, turned by %.0f degrees: goes %.3f %.3f %.3f m and turns %.3f; the hips and the spine stand %.4f m and %.4f off, the hips %.4f m beside the root\n", above ? " below a node" : "", by_path ? ", named by its path" : "",
                        static_cast<double>(degrees), static_cast<double>(goes.position.x), static_cast<double>(goes.position.y), static_cast<double>(goes.position.z), static_cast<double>(an::qangle(goes.rotation)), static_cast<double>(off), static_cast<double>(turned), static_cast<double>(wanders));
            JAGE_CHECK(an::length(an::sub(goes.position, an::Vec3{0, 0, 1})) < 2e-3f && std::abs(an::qangle(goes.rotation) - kTurn) < 2e-3f);
            JAGE_CHECK(off < 2e-3f && turned < 5e-3f && wanders < 2e-3f);
        }
    }
}

// The command keeps the way of a model file's loop; in a project the take's import settings decide, in place unless they say root_motion.
JAGE_TEST(clips, the_retarget_command_keeps_the_way_of_a_loop) {
    namespace p = jage::platform;
    namespace j = jage::core::json;
    const jage::test::TempDir dir("retarget-way", false);
    const auto in = [&](const char* name) { return p::join(dir.path(), name); };
    std::vector<float> data{0, 0.5f, 1, 0, 0, 0, 0, 0, 1, 0, 0, 2};
    for (const float end : {0.0f, 0.2f}) for (const float angle : {0.0f, 0.1f, end}) {
        const an::Quat q = an::qaxis_angle({1, 0, 0}, angle);
        data.insert(data.end(), {q.x, q.y, q.z, q.w});
    }
    std::vector<std::uint8_t> bytes(data.size() * sizeof(float));
    std::memcpy(bytes.data(), data.data(), bytes.size());
    const std::string gltf = R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "root", "children": [1]}, {"name": "Hips", "translation": [0, 1, 0], "children": [2]}, {"name": "Spine", "translation": [0, 0.2, 0]}],
        "buffers": [{"uri": "walk.bin", "byteLength": 144}],
        "bufferViews": [{"buffer": 0, "byteLength": 12}, {"buffer": 0, "byteOffset": 12, "byteLength": 36}, {"buffer": 0, "byteOffset": 48, "byteLength": 48}, {"buffer": 0, "byteOffset": 96, "byteLength": 48}],
        "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "SCALAR", "min": [0], "max": [1]}, {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
                      {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC4"}, {"bufferView": 3, "componentType": 5126, "count": 3, "type": "VEC4"}],
        "animations": [{"name": "Loops", "samplers": [{"input": 0, "output": 1}, {"input": 0, "output": 2}], "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}, {"sampler": 1, "target": {"node": 1, "path": "rotation"}}]},
                       {"name": "Ends", "samplers": [{"input": 0, "output": 1}, {"input": 0, "output": 3}], "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}, {"sampler": 1, "target": {"node": 1, "path": "rotation"}}]}]})";
    JAGE_CHECK(p::create_directories(in("project/assets")) && p::write_text(in("project/project.json"), "{}"));
    for (const char* place : {"", "project/assets/"}) JAGE_CHECK(p::write_text(in((std::string(place) + "walk.gltf").c_str()), gltf) && p::write_file(in((std::string(place) + "walk.bin").c_str()), bytes));
    const an::Avatar source = walker("tall", 1, true, "Hips", "Spine"), target = walker("small", 0.5f, true, "pelvis", "spine_01");
    JAGE_CHECK(p::write_text(in("tall.avatar.json"), j::write(an::avatar_to_json(source))) && p::write_text(in("small.avatar.json"), j::write(an::avatar_to_json(target))));
    const auto manifest = [&](const char* settings) {
        return p::write_text(in("project/assets.manifest.json"), std::string(R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "c11b0000000000a7", "path": "walk.gltf", "licence": "proprietary", "settings": )") + settings + R"(, "subassets": []}]})");
    };
    const auto bake = [&](const char* model, const char* name, bool loops) {
        const std::string from = in(model), to = in("out.clip.json"), tall = in("tall.avatar.json"), small = in("small.avatar.json");
        (void)p::remove_file(to);
        const std::vector<std::string_view> args{"retarget", from, small, "--source-avatar", tall, "--clip", name, "--out", to};
        std::string text, error;
        j::Value v;
        j::ParseError pe;
        an::ClipSource track;
        const bool ok = jage::core::run_command(*jage::core::find_command("anim"), args) == 0 && p::read_text(to, text) && j::parse(text, v, pe) && an::clip_from_json(v, track, error);
        JAGE_CHECK(ok && track.settings.loop == loops);
        return ok ? an::root_motion(an::compress(track, {}, &target.skeleton), 0, 1).position.z : -1.0f;
    };
    JAGE_CHECK(std::abs(bake("walk.gltf", "Loops", true) - 1) < 1e-3f && std::abs(bake("walk.gltf", "Ends", false) - 1) < 1e-3f);
    JAGE_CHECK(manifest("{}") && std::abs(bake("project/assets/walk.gltf", "Loops", true)) < 1e-3f);
    JAGE_CHECK(manifest(R"({"clips": {"Loops": {"root_travel": "root_motion"}}})") && std::abs(bake("project/assets/walk.gltf", "Loops", true) - 1) < 1e-3f);
}

// Bug: the root was asked for again once the import had taken the way out, so a node that travelled evenly stood still by then and the hips' sway became the way.
JAGE_TEST(clips, an_even_way_above_the_bones_stays_the_root_after_the_import_took_it_out) {
    jage::assets::Model m;
    m.nodes.resize(3);
    const char* names[] = {"Armature", "hips", "spine"};
    for (std::size_t i = 0; i < 3; ++i) m.nodes[i].name = names[i], m.nodes[i].parent = static_cast<int>(i) - 1, m.nodes[i].bone = i > 0;
    m.nodes[0].children = {1}, m.nodes[1].children = {2}, m.roots = {0};
    m.clips.resize(1);
    m.clips[0].name = "walk", m.clips[0].duration = 1;
    const auto channel = [&](int node, jage::assets::AnimationChannel::Path path, std::vector<float> times, std::vector<float> values) {
        auto& c = m.clips[0].channels.emplace_back();
        c.node = node, c.path = path, c.times = std::move(times), c.values = std::move(values);
    };
    using Path = jage::assets::AnimationChannel::Path;
    channel(1, Path::Translation, {0, 0.5f, 1}, {0, 1, 0, 0.05f, 0.95f, 0, 0, 1, 0});
    channel(0, Path::Translation, {0, 1}, {0, 0, 0, 0, 0, 1.3f});
    channel(2, Path::Rotation, {0, 0.5f, 1}, {0, 0, 0, 1, 0.3826834f, 0, 0, 0.9238795f, 0, 0, 0, 1});
    jage::assets::apply_model_import_settings(m, {});
    an::Skeleton rig;
    std::vector<int> joints;
    std::string error;
    an::ClipSource source;
    JAGE_CHECK(an::skeleton_from_model(m, -1, rig, joints, error) && an::clip_from_model(m, 0, source, error));
    const an::Clip walk = an::compress(source, an::Compression{}, &rig);
    const an::Vec3 goes = an::root_motion(walk, 0, 0.5f).position;
    std::printf("    in place, the way is on %s: %.3f m in half the take, %s\n", walk.root_bone.c_str(), static_cast<double>(an::length(goes)), m.clips[0].decision.reason.c_str());
    JAGE_CHECK(m.clips[0].decision.travel_removed && walk.root_bone == "Armature" && an::length(goes) < 1e-3f);
}

// Bug: Blender's FBX export keeps a still curve on the armature's node; the walk took it for its way and lost cycle and root motion.
JAGE_TEST(clips, a_blender_walk_with_a_curve_on_its_armature_goes_where_its_glb_goes) {
    namespace p = jage::platform;
    const jage::test::TempDir dir("blender-way", false);
    const std::string project = p::join(dir.path(), "project");
    JAGE_CHECK(p::create_directories(p::join(project, "assets")) && p::write_text(p::join(project, "project.json"), "{}"));
    for (const char* name : {"blender_rig_all_actions.fbx", "blender_rig.glb"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_ASSETS_MODEL_FIXTURES, name), bytes) && p::write_file(p::join(project, std::string("assets/") + name), bytes));
    }
    for (const bool travels : {false, true}) {
        const std::string settings = travels ? R"({"root_travel": "root_motion"})" : "{}";
        JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "c11b0000000000b1", "path": "blender_rig_all_actions.fbx", "licence": "proprietary", "settings": {"clips": {"Armature|Walk": )" + settings + R"(}}, "subassets": []}, {"id": "c11b0000000000b2", "path": "blender_rig.glb", "licence": "proprietary", "settings": {"clips": {"Walk": )" + settings + R"(}}, "subassets": []}]})"));
        for (const char* name : {"blender_rig_all_actions.fbx", "blender_rig.glb"}) {
            std::vector<an::Clip> clips;
            an::Skeleton rig;
            std::string error;
            JAGE_CHECK(an::project_clips_of(project, name, clips, &rig, error) && clips.size() == 1);
            if (clips.size() != 1) { std::printf("    %s\n", error.c_str()); return; }
            const an::Clip& walk = clips[0];
            const float goes = an::root_motion(walk, 0, walk.duration).position.z;
            std::printf("    %s, %s: its way is on %s, %s, %.3f m\n", name, travels ? "with its way" : "in place", walk.root_bone.c_str(), walk.settings.loop ? "loops" : "plays once", static_cast<double>(goes));
            JAGE_CHECK(walk.root_bone == "pelvis" && walk.settings.loop && std::abs(goes - (travels ? 1.2f : 0.0f)) < 2e-3f);
        }
    }
}

JAGE_TEST(clips, a_damaged_clip_cannot_wrap_its_name_or_frame_byte_count) {
    an::Clip clip;
    clip.tracks.emplace_back();
    auto bytes = an::serialize_clip(clip);
    an::Clip out;
    JAGE_CHECK(an::deserialize_clip(bytes, out));
    constexpr std::uint32_t name_length = 8, frame_count = 8 + 4 + 16 + 4 + 4 + 3;
    if (bytes.size() < frame_count + 4) { JAGE_CHECK(false); return; }
    const auto size = static_cast<std::uint32_t>(bytes.size());
    const std::uint32_t huge = 0xffffffffu, wrapped = 0x80000000u;
    JAGE_CHECK(!jage::core::in_bounds<std::uint32_t>(size, name_length + 4, huge, 1));
    JAGE_CHECK(!jage::core::in_bounds<std::uint32_t>(size, frame_count + 4, wrapped, 2));
    std::memcpy(bytes.data() + name_length, &huge, 4);
    JAGE_CHECK(!an::deserialize_clip(bytes, out));
    bytes = an::serialize_clip(clip);
    std::memcpy(bytes.data() + frame_count, &wrapped, 4);
    JAGE_CHECK(!an::deserialize_clip(bytes, out));
}

// Bug: a .gltf whose text starts with white space loads, but its clip key named no buffer, so a changed scene.bin kept the old clip.
JAGE_TEST(clips, a_gltf_clip_key_reads_the_buffers_of_text_with_leading_white_space) {
    namespace p = jage::platform;
    std::uint64_t wave = 0;
    const jage::test::TempDir root_dir = clip_project("clip-space", "\n  " + fixture_gltf(), wave);
    const std::string& root = root_dir.path();
    std::string error, before, after;
    an::Clip clip;
    {
        an::detail::ProjectAssets assets(root);
        JAGE_CHECK(assets.clip(wave, clip, error, &before));
    }
    std::vector<std::uint8_t> bin;
    JAGE_CHECK(p::read_file(p::join(root, "assets/props/scene.bin"), bin) && !bin.empty());
    bin.back() = static_cast<std::uint8_t>(bin.back() ^ 0x01u);
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/scene.bin"), bin));
    {
        an::detail::ProjectAssets assets(root);
        JAGE_CHECK(assets.clip(wave, clip, error, &after));
    }
    JAGE_CHECK(!before.empty() && before != after);
    (void)p::remove_directory(root);
}

// Bug: the clip key read every buffer a glTF names, a meshopt fallback the loader skips too, so a model that imports had no clips.
JAGE_TEST(clips, a_gltf_clip_key_skips_the_meshopt_fallback_its_loader_skips) {
    namespace p = jage::platform;
    namespace js = jage::core::json;
    js::Value doc;
    js::ParseError pe;
    JAGE_CHECK(js::parse(fixture_gltf(), doc, pe) && doc.find("buffers") != nullptr);
    if (doc.find("buffers") == nullptr) return;
    js::Value fallback;
    JAGE_CHECK(js::parse(R"({"uri": "absent-fallback.bin", "byteLength": 4, "extensions": {"EXT_meshopt_compression": {"fallback": true}}})", fallback, pe));
    doc.find("buffers")->as_array().push_back(fallback);
    doc.set("extensionsUsed", js::Value(js::Array{js::Value(std::string("EXT_meshopt_compression"))}));
    std::uint64_t wave = 0;
    const jage::test::TempDir root_dir = clip_project("clip-fallback", js::write(doc), wave);
    const std::string& root = root_dir.path();
    std::string error;
    an::Clip clip;
    an::detail::ProjectAssets assets(root);
    JAGE_CHECK(assets.clip(wave, clip, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    (void)p::remove_directory(root);
}

// Bug: the project's model stayed loaded by its path, so a clip asked after its buffer changed stored the old motion under the new key.
JAGE_TEST(clips, a_clip_asked_after_its_buffer_changed_comes_from_the_new_bytes) {
    namespace p = jage::platform;
    namespace js = jage::core::json;
    js::Value doc;
    js::ParseError pe;
    JAGE_CHECK(js::parse(fixture_gltf(), doc, pe) && doc.find("animations") != nullptr);
    if (doc.find("animations") == nullptr) return;
    js::Value second = doc.find("animations")->as_array().front();
    second.set("name", js::Value(std::string("Wave2")));
    doc.find("animations")->as_array().push_back(std::move(second));
    std::uint64_t wave = 0;
    const jage::test::TempDir root_dir = clip_project("clip-stale-model", js::write(doc), wave);
    const std::string& root = root_dir.path();
    const jage::assets::AssetId wave2 = jage::assets::AssetId::sub(jage::assets::AssetId::parse("c11b0000000000a2"), "clip:Wave2");
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(root, "assets.manifest.json"), manifest));
    const std::size_t at = manifest.find("}]}]}");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    manifest.insert(at + 1, R"(, {"name": "clip:Wave2", "id": ")" + wave2.str() + R"("})");
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), manifest));
    std::string error, file;
    an::Clip clip;
    std::vector<std::uint8_t> asked_late, asked_fresh;
    {
        an::detail::ProjectAssets assets(root);
        JAGE_CHECK(assets.clip(wave, clip, error));
        // the first key of the translation the clips move node 3 by, half a metre further
        std::vector<std::uint8_t> bin;
        JAGE_CHECK(p::read_file(p::join(root, "assets/props/scene.bin"), bin) && bin.size() >= 10576);
        float x = 0;
        std::memcpy(&x, bin.data() + 10572, 4);
        x += 0.5f;
        std::memcpy(bin.data() + 10572, &x, 4);
        JAGE_CHECK(p::write_file(p::join(root, "assets/props/scene.bin"), bin));
        JAGE_CHECK(assets.clip(wave2.value, clip, error, &file) && p::read_file(file, asked_late));
    }
    JAGE_CHECK(p::remove_directory(p::join(root, "cache")));
    {
        an::detail::ProjectAssets assets(root);
        JAGE_CHECK(assets.clip(wave2.value, clip, error, &file) && p::read_file(file, asked_fresh));
    }
    JAGE_CHECK(!asked_fresh.empty() && asked_late == asked_fresh);
    (void)p::remove_directory(root);
}

// A kept model checks content for unsettled inputs, so an equal-size same-stamp buffer edit reloads it.
JAGE_TEST(clips, a_kept_model_reloads_after_a_same_size_same_stamp_edit_before_it_settles) {
    namespace p = jage::platform;
    std::uint64_t wave = 0;
    const jage::test::TempDir root_dir = clip_project("kept-model-same-stamp", fixture_gltf(), wave);
    const std::string& root = root_dir.path();
    const std::string gltf_path = p::join(root, "assets/props/scene.gltf");
    const std::string bin_path = p::join(root, "assets/props/scene.bin");
    const std::int64_t ahead = (p::wall_ns() / 1'000'000'000 + 3600) * 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(gltf_path, ahead) && p::set_modified_time(bin_path, ahead));

    an::detail::ProjectAssets assets(root);
    std::string error;
    const jage::assets::Model* first = assets.model("props/scene.gltf", error);
    JAGE_CHECK(first != nullptr && error.empty());
    if (first == nullptr) return;
    float before_x = 0;
    JAGE_CHECK(first_translation_x(*first, before_x));
    JAGE_CHECK(assets.model("props/scene.gltf", error) == first);

    std::vector<std::uint8_t> bin;
    JAGE_CHECK(p::read_file(bin_path, bin) && bin.size() >= 10576);
    float x = 0;
    std::memcpy(&x, bin.data() + 10572, 4);
    x += 0.5f;
    std::memcpy(bin.data() + 10572, &x, 4);
    JAGE_CHECK(p::write_file(bin_path, bin) && p::set_modified_time(bin_path, ahead));

    const jage::assets::Model* after = assets.model("props/scene.gltf", error);
    JAGE_CHECK(after != nullptr && error.empty());
    if (after == nullptr) return;
    float after_x = 0;
    JAGE_CHECK(first_translation_x(*after, after_x));
    JAGE_CHECK(std::fabs((after_x - before_x) - 0.5f) < 1e-4f);

    const std::int64_t back = (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(gltf_path, back) && p::set_modified_time(bin_path, back));
    const jage::assets::Model* settled = assets.model("props/scene.gltf", error);
    JAGE_CHECK(settled != nullptr && assets.model("props/scene.gltf", error) == settled);
}

// A model loaded within two seconds of an edit: the ask that finds its bytes unchanged after that time settles its stamps, so later asks read no file,
// and other bytes under the old size and time load again by their change time.
JAGE_TEST(clips, a_kept_models_stamps_settle_at_a_matching_ask) {
    namespace p = jage::platform;
    std::uint64_t wave = 0;
    const jage::test::TempDir root_dir = clip_project("kept-model-settles", fixture_gltf(), wave);
    const std::string gltf = p::join(root_dir.path(), "assets/props/scene.gltf"), bin = p::join(root_dir.path(), "assets/props/scene.bin");
    const std::int64_t edited = p::wall_ns() - 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(gltf, edited) && p::set_modified_time(bin, edited));
    an::detail::ProjectAssets assets(root_dir.path());
    std::string error;
    const jage::assets::Model* first = assets.model("props/scene.gltf", error);
    float loaded_x = 0, now_x = 0;
    JAGE_CHECK(first != nullptr && first_translation_x(*first, loaded_x));
    while (p::wall_ns() - edited < 2'400'000'000) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    JAGE_CHECK(assets.model("props/scene.gltf", error) == first);
    const std::uint64_t checked = assets.files_checked();
    JAGE_CHECK(checked > 0 && assets.model("props/scene.gltf", error) == first && assets.files_checked() == checked);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(bin, bytes) && bytes.size() >= 10576);
    const float moved = loaded_x + 0.5f;
    std::memcpy(bytes.data() + 10572, &moved, 4);
    JAGE_CHECK(p::write_file(bin, bytes) && p::set_modified_time(bin, edited));
    const jage::assets::Model* now = assets.model("props/scene.gltf", error);
    JAGE_CHECK(now != nullptr && first_translation_x(*now, now_x) && now_x == moved);
}

// A unit in a folder's model.settings.json scales the skeleton and the clips as the import scales the mesh, and creating, editing or removing the file reloads a kept model.
JAGE_TEST(clips, a_folder_settings_file_scales_the_skeleton_like_the_imported_mesh) {
    namespace a = jage::assets;
    namespace p = jage::platform;
    std::uint64_t wave = 0;
    const jage::test::TempDir root_dir = clip_project("folder-settings", fixture_gltf(), wave);
    const std::string& root = root_dir.path();
    const std::string settings = p::join(root, "assets/props/model.settings.json");
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), "{}"));
    an::detail::ProjectAssets assets(root);
    std::string error;
    const auto tip = [](const a::Model& m) { return m.nodes.size() > 2 ? m.nodes[2].translation.y : -1.0f; };
    const auto inverse = [](const a::Model& m) { return m.skins.empty() || m.skins[0].inverse_bind.size() < 2 ? a::Mat4{} : m.skins[0].inverse_bind[1]; };
    const a::Model* plain = assets.model("props/scene.gltf", error);
    JAGE_CHECK(plain != nullptr && std::fabs(tip(*plain) - 1.0f) < 1e-6f);
    const auto imported = [&](a::Model& out) {
        a::Database db(root);
        if (!db.open()) return false;
        db.scan();
        const auto rec = db.find_path("props/scene.gltf");
        std::vector<std::uint8_t> bytes;
        return rec != nullptr && rec->imported && p::read_file(p::join(rec->intermediate_dir, "model.bin"), bytes) && a::deserialize_model(bytes, out);
    };
    const struct { const char* text; float unit; } cases[] = {{R"({"unit": "cm"})", 0.01f}, {R"({"unit": "mm"})", 0.001f}, {nullptr, 1.0f}};
    jage::jobs::start();
    for (const auto& c : cases) {
        JAGE_CHECK(c.text != nullptr ? p::write_text(settings, c.text) : p::remove_file(settings));
        a::Model mesh;
        JAGE_CHECK(imported(mesh) && std::fabs(tip(mesh) - c.unit) < 1e-6f);
        const a::Model* rig = assets.model("props/scene.gltf", error);
        JAGE_CHECK(rig != nullptr && error.empty());
        if (rig == nullptr) break;
        JAGE_CHECK(tip(*rig) == tip(mesh));
        const a::Mat4 want = inverse(mesh), got = inverse(*rig);
        JAGE_CHECK(std::memcmp(&want, &got, sizeof want) == 0);
        JAGE_CHECK(assets.model("props/scene.gltf", error) == rig);
        // the anim commands read the file in its project the same way
        std::vector<an::Clip> clips;
        an::Skeleton told, made;
        std::vector<int> joints;
        JAGE_CHECK(an::clips_of(p::join(root, "assets/props/scene.gltf"), clips, &told, error) && an::skeleton_from_model(mesh, 0, made, joints, error));
        JAGE_CHECK(told.size() == made.size() && std::ranges::equal(told.rest, made.rest, [](const auto& x, const auto& y) { return x.t.y == y.t.y; }));
        JAGE_CHECK(std::ranges::any_of(told.rest, [&](const auto& r) { return std::fabs(r.t.y - c.unit) < 1e-6f; }));
    }
    jage::jobs::stop();
}

// Bug: a clip of a .gltf was keyed by the .gltf text alone, so a changed buffer beside it kept the old clip in the derivation cache.
JAGE_TEST(clips, a_gltf_clip_is_keyed_by_the_buffers_beside_it) {
    namespace a = jage::assets;
    namespace p = jage::platform;
    const jage::test::TempDir root_tmp_2("animation-clip-key", false);
    const std::string& root = root_tmp_2.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> gltf, bin;
    JAGE_CHECK(p::read_file(JAGE_ASSETS_MODEL_FIXTURES "/scene.gltf", gltf) && p::read_file(JAGE_ASSETS_MODEL_FIXTURES "/scene.bin", bin) && !bin.empty());
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/scene.gltf"), gltf) && p::write_file(p::join(root, "assets/props/scene.bin"), bin));
    const a::AssetId id = a::AssetId::parse("c11b0000000000a1");
    const a::AssetId wave = a::AssetId::sub(id, "clip:Wave");
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "c11b0000000000a1", "path": "props/scene.gltf", "licence": "proprietary", "settings": {}, "subassets": [{"name": "clip:Wave", "id": ")" + wave.str() + R"("}]}]})"));
    auto derived = [&] {
        std::size_t n = 0;
        std::vector<p::FileInfo> shards;
        if (p::list_directory(p::join(root, "cache/derived"), shards))
            for (const p::FileInfo& s : shards) {
                std::vector<p::FileInfo> files;
                if (p::list_directory(p::join(p::join(root, "cache/derived"), s.name), files)) n += files.size();
            }
        return n;
    };
    std::string error;
    {
        an::detail::ProjectAssets assets(root);
        an::Clip clip;
        JAGE_CHECK(assets.opened() && assets.clip(wave.value, clip, error));
    }
    JAGE_CHECK(derived() == 1);
    bin.back() = static_cast<std::uint8_t>(bin.back() ^ 0x01u);
    JAGE_CHECK(p::write_file(p::join(root, "assets/props/scene.bin"), bin));
    {
        an::detail::ProjectAssets assets(root);
        an::Clip clip;
        JAGE_CHECK(assets.clip(wave.value, clip, error));
    }
    JAGE_CHECK(derived() == 2);
    (void)p::remove_directory(root);
}

namespace {
constexpr int kTakes = 50;
// A body of four bones in one .glb with several takes, take k going `metres` + k / 100 along z in its second.
std::vector<std::uint8_t> many_takes(float metres, int count = kTakes) {
    std::vector<float> data{0, 0.5f, 1};
    std::string accessors = R"({"bufferView": 0, "componentType": 5126, "count": 3, "type": "SCALAR", "min": [0], "max": [1]})", animations;
    for (int k = 0; k < count; ++k) {
        const float way = metres + static_cast<float>(k) / 100;
        data.insert(data.end(), {0, 0, 0, 0, 0, way / 2, 0, 0, way});
        accessors += R"(, {"bufferView": 0, "byteOffset": )" + std::to_string(12 + 36 * k) + R"(, "componentType": 5126, "count": 3, "type": "VEC3"})";
        animations += std::string(k != 0 ? ", " : "") + R"({"name": "Take)" + std::to_string(k) + R"(", "samplers": [{"input": 0, "output": )" + std::to_string(k + 1) + R"(}], "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}]})";
    }
    const std::string size = std::to_string(data.size() * sizeof(float));
    std::string json = R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "root", "children": [1]}, {"name": "Hips", "translation": [0, 1, 0], "children": [2, 3]},
        {"name": "LeftFoot", "translation": [0.1, -0.9, 0]}, {"name": "RightFoot", "translation": [-0.1, -0.9, 0]}], "buffers": [{"byteLength": )" + size + R"(}], "bufferViews": [{"buffer": 0, "byteLength": )" + size + R"(}],
        "accessors": [)" + accessors + R"(], "animations": [)" + animations + "]}";
    json.resize((json.size() + 3) / 4 * 4, ' ');
    std::vector<std::uint8_t> out;
    const auto word = [&out](std::size_t v) { for (int b = 0; b < 4; ++b) out.push_back(static_cast<std::uint8_t>(v >> (8 * b))); };
    const std::size_t bytes = data.size() * sizeof(float);
    word(0x46546C67), word(2), word(12 + 8 + json.size() + 8 + bytes), word(json.size()), word(0x4E4F534A);
    out.insert(out.end(), json.begin(), json.end());
    word(bytes), word(0x004E4942);
    const std::size_t at = out.size();
    out.resize(at + bytes);
    std::memcpy(out.data() + at, data.data(), bytes);
    return out;
}
constexpr std::uint64_t kTableA = 0xda7a00000000000aull, kTableB = 0xda7a00000000000bull, kTakesGraph = 0xda7a00000000000cull;
std::uint64_t take_id(int k) { return jage::assets::AssetId::sub(jage::assets::AssetId::parse("c11b0000000000a9"), "clip:Take" + std::to_string(k)).value; }
bool put_takes(const std::string& root, float metres, std::int64_t age_ns = 86'400'000'000'000, int count = kTakes) {
    const std::string file = jage::platform::join(root, "assets/body.glb");
    return jage::platform::write_file(file, many_takes(metres, count)) && jage::platform::set_modified_time(file, jage::platform::wall_ns() / 1'000'000'000 * 1'000'000'000 - age_ns);
}
// A project with that body, two pose tables of all its takes, the first naming take 0 twice, and a graph of them.
constexpr std::uint64_t kTakesMask = 0xda7a00000000000dull;
jage::test::TempDir takes_project(const char* tag, int count = kTakes, bool split = false) {
    namespace p = jage::platform;
    jage::test::TempDir dir(tag, false);
    const std::string& root = dir.path();
    std::string takes, rows, motions;
    for (int k = 0; k < count; ++k) {
        const std::string id = jage::assets::AssetId{take_id(k)}.str(), then = k != 0 ? ", " : "";
        takes += then + R"({"name": "clip:Take)" + std::to_string(k) + R"(", "id": ")" + id + R"("})";
        rows += then + R"({"clip": ")" + id + R"("})";
        motions += then + R"({"name": "m)" + std::to_string(k) + R"(", "clip": ")" + id + R"("})";
    }
    const auto entry = [](std::uint64_t id, const char* path, const std::string& subs) {
        const char* settings = subs.empty() ? "{}" : R"({"clips": {"Take0": {"root_travel": "root_motion"}}})";
        return R"({"id": ")" + jage::assets::AssetId{id}.str() + R"(", "path": ")" + path + R"(", "licence": "proprietary", "settings": )" + settings + R"(, "subassets": [)" + subs + "]}";
    };
    const std::string again = R"(, {"clip": ")" + jage::assets::AssetId{take_id(0)}.str() + R"("})";
    JAGE_CHECK(p::create_directories(p::join(root, "assets")) && p::write_text(p::join(root, "project.json"), "{}") && put_takes(root, 1, 86'400'000'000'000, count));
    JAGE_CHECK(p::write_text(p::join(root, "assets/whole.avatarmask.json"), R"({"format":"jage-avatar-mask","default_weight":1})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/a.posedb.json"), R"({"format": "jage-pose-db", "version": 1, "name": "a", "clips": [)" + rows + again + "]}"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/b.posedb.json"), R"({"format": "jage-pose-db", "version": 1, "name": "b", "clips": [)" + rows + "]}"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/takes.animgraph.json"), R"({"format": "jage-anim-graph", "name": "g", "motions": [)" + motions + R"(], "layers": [{"name": "Base", "machine": {"name": "Base", "default": "S", "states": [{"name": "S", "motion": 0}]}}]})"));
    const std::string header = R"({"version": 1, "default_licence": "proprietary", "entries": [)";
    const auto table = entry(kTableB, "b.posedb.json", "");
    const auto first = header + entry(0xc11b0000000000a9ull, "body.glb", takes) + ", " + entry(kTableA, "a.posedb.json", "") + ", ";
    const auto last = entry(kTakesGraph, "takes.animgraph.json", "") + ", " + entry(kTakesMask, "whole.avatarmask.json", "") + "]}";
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), first + table + ", " + last));
    if (split) {
        an::detail::ProjectAssets files(root);
        an::PoseDatabase warm;
        std::string error;
        JAGE_CHECK(files.pose_database(kTableB, warm, error));
        JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), first + last));
        JAGE_CHECK(p::create_directories(p::join(root, "sealed/extra")));
        JAGE_CHECK(p::write_text(p::join(root, "sealed/extra/assets.manifest.json"), header + table + "]}"));
    }
    return dir;
}
struct SourceCounts {
    std::uint64_t read = an::model_sources_read(), parsed = an::model_sources_parsed(), compressed = an::clip_compressions();
    // since it was made: reads, parses and compressions of model files
    [[nodiscard]] std::array<std::uint64_t, 3> now() const { return {an::model_sources_read() - read, an::model_sources_parsed() - parsed, an::clip_compressions() - compressed}; }
};
using Counts = std::array<std::uint64_t, 3>;
void told(const char* what, const Counts& c) { std::printf("    %s: %llu reads, %llu parses, %llu compressions\n", what, static_cast<unsigned long long>(c[0]), static_cast<unsigned long long>(c[1]), static_cast<unsigned long long>(c[2])); }
// One start of the project: what a scene's load reads ahead, then the first ticks of a body for each table and of one with the graph.
Counts start_of(const std::string& root) {
    an::reset_system();
    an::bind_project(root);
    const SourceCounts since;
    const std::uint64_t ids[] = {kTakesGraph};
    an::read_ahead(ids);
    jage::ecs::World w;
    for (const std::uint64_t table : {kTableA, kTableB, std::uint64_t{0}}) {
        if (table == 0) w.get<an::Animator>(w.create<an::Animator, jage::scene::Transform, jage::scene::LocalToWorld>())->graph.id = kTakesGraph;
        else w.get<an::MotionMatcher>(w.create<an::Animator, an::MotionMatcher, jage::scene::Transform, jage::scene::LocalToWorld>())->database.id = table;
    }
    for (int k = 0; k < 2; ++k) an::tick_world(w, 1.0 / 60);
    const Counts out = since.now();
    JAGE_CHECK(an::stats().animators == 3);
    an::reset_system();
    return out;
}
// A built game's folder: read only, answered from disk, with the reads of the body's file counted.
class TakesMount final : public jage::platform::MountedTree {
public:
    explicit TakesMount(std::string root) : root_(std::move(root)) {}
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        if (relative.ends_with(".glb")) reads_.fetch_add(1);
        if (relative.ends_with(".avatarmask.json")) masks.fetch_add(1);
        if (relative.ends_with(".posedb.json")) {
            tables.fetch_add(1);
            if (miss.load()) return false;
            if (!jage::core::on_frame_thread()) while (hold.load()) jage::platform::sleep_ns(100'000);
        }
        return jage::platform::read_disk_file(jage::platform::join(root_, relative), out);
    }
    bool stat(std::string_view relative, jage::platform::FileInfo& out) const override { return jage::platform::stat_beneath(jage::platform::join(root_, relative), root_, out); }
    bool list(std::string_view relative, std::vector<jage::platform::FileInfo>& out) const override {
        if (relative == "sealed" && hidden.load()) {
            listed.store(true);
            if (!jage::core::on_frame_thread()) while (hold_parts.load()) jage::platform::sleep_ns(100'000);
            out.clear();
            return true;
        }
        return jage::platform::list_directory_beneath(jage::platform::join(root_, relative), root_, out);
    }
    mutable std::atomic<bool> listed{false};
    std::atomic<bool> hidden{false}, hold_parts{false}, miss{false};
    [[nodiscard]] int reads() const { return reads_.load(); }
    mutable std::atomic<int> tables{0}, masks{0};
    std::atomic<bool> hold{false};

private:
    std::string root_;
    mutable std::atomic<int> reads_{0};
};
}  // namespace

// Bug: every take of a pose table or a graph read, hashed and parsed its whole model file again, so 302 takes of a 202 MB file took 105 s before the first step.
JAGE_TEST(clips, a_start_reads_and_parses_a_model_file_once_for_all_its_takes) {
    namespace p = jage::platform;
    const jage::test::TempDir dir = takes_project("takes-once");
    const std::string& root = dir.path();
    const Counts cold = start_of(root), warm = start_of(root);
    told("a start with an empty cache", cold), told("a start with a warm one", warm);
    JAGE_CHECK(cold[0] == 1 && cold[1] == 1 && cold[2] == kTakes);
    JAGE_CHECK(warm[0] == 1 && warm[1] <= 1 && warm[2] == 0);
    // written a moment ago or on a machine whose clock runs ahead, its content decides at every ask, and a table is one ask
    JAGE_CHECK(put_takes(root, 1, -3'600'000'000'000));
    an::PoseDatabase table;
    std::string error, derived;
    {
        an::detail::ProjectAssets assets(root);
        const SourceCounts since;
        JAGE_CHECK(assets.pose_database(kTableA, table, error) && table.clips.size() == kTakes + 1);
        told("a table of a file not settled", since.now());
        JAGE_CHECK(since.now()[0] == 1);
    }
    // some takes derived and others not: the bytes the first ones were keyed by are the ones the model is loaded from
    JAGE_CHECK(put_takes(root, 1));
    an::Clip clip;
    an::detail::ProjectAssets assets(root);
    JAGE_CHECK(assets.clip(take_id(kTakes - 1), clip, error, &derived) && p::remove_file(derived));
    an::detail::ProjectAssets half(root);
    const SourceCounts since;
    JAGE_CHECK(half.pose_database(kTableB, table, error) && table.clips.size() == kTakes);
    told("a table with one take to derive", since.now());
    JAGE_CHECK((since.now() == Counts{1, 1, 1}));
}

// The takes of a built game come from its mounted folder: the same one read of the file.
JAGE_TEST(clips, a_built_game_reads_a_model_file_once_for_all_its_takes) {
    namespace p = jage::platform;
    const jage::test::TempDir dir = takes_project("takes-built");
    const std::string& root = dir.path();
    (void)start_of(root);
    const auto tree = std::make_shared<TakesMount>(root);
    p::mount(root, tree);
    const Counts built = start_of(root);
    p::unmount(root);
    std::printf("    the built game read its model file %d times\n", tree->reads());
    JAGE_CHECK(tree->reads() == 1 && built[2] == 0);
}

// A package holds a model's rig and its takes, not its source: a start reads, hashes and parses no model file and plays the same.
JAGE_TEST(clips, a_built_game_starts_without_the_source_of_its_takes) {
    namespace p = jage::platform;
    const jage::test::TempDir dir = takes_project("takes-rig");
    const std::string& root = dir.path();
    (void)start_of(root);
    const auto look = [&](std::vector<std::uint8_t>& takes, an::Skeleton& rig) {
        an::detail::ProjectAssets assets(root);
        an::PoseDatabase table;
        an::Clip first;
        std::string error;
        JAGE_CHECK(assets.pose_database(kTableA, table, error) && assets.clip_rig(take_id(0), rig, error) && assets.take("body.glb", "", first, error));
        for (const an::Clip& c : table.clips) { const auto bytes = an::serialize_clip(c); takes.insert(takes.end(), bytes.begin(), bytes.end()); }
        const auto bytes = an::serialize_clip(first);
        takes.insert(takes.end(), bytes.begin(), bytes.end());
    };
    std::vector<std::uint8_t> of_source, of_rig;
    an::Skeleton source_rig, rig;
    look(of_source, source_rig);
    std::vector<std::string> files;
    std::string error, rig_file;
    JAGE_CHECK(an::derive_model_clips(root, "body.glb", files, error, &rig_file) && files.size() == static_cast<std::size_t>(kTakes));
    std::vector<std::uint8_t> bytes;
    const std::string ships = p::join(root, an::model_rig_path(0xc11b0000000000a9ull));
    JAGE_CHECK(p::read_file(rig_file, bytes) && p::create_directories(std::string(p::parent_path(ships))) && p::write_file(ships, bytes));
    const auto tree = std::make_shared<TakesMount>(root);
    p::mount(root, tree);
    const Counts with_source = start_of(root);
    const int reads = tree->reads();
    // a mounted folder is read only
    p::unmount(root);
    JAGE_CHECK(p::remove_file(p::join(root, "assets/body.glb")));
    p::mount(root, tree);
    const SourceCounts before;
    const Counts built = start_of(root);
    look(of_rig, rig);
    an::Clip lost;
    an::detail::ProjectAssets assets(root);
    JAGE_CHECK(!assets.take("body.glb", "NoTake", lost, error) && error.find("holds no take NoTake") != std::string::npos);
    p::unmount(root);
    std::printf("    the built game read its model file %d times with the source beside it, %llu times without\n", reads, static_cast<unsigned long long>(before.now()[0]));
    JAGE_CHECK(reads == 0 && with_source[2] == 0 && built[2] == 0 && before.now()[0] == 0 && before.now()[1] == 0);
    JAGE_CHECK(!of_source.empty() && of_rig == of_source && rig.names == source_rig.names && rig.parents == source_rig.parents);
}

// One read a start keeps what the stamps tell: a file written again is read again, whatever its size and time, and a missing one is asked for again.
JAGE_TEST(clips, a_model_file_written_again_is_read_again_for_its_takes) {
    namespace p = jage::platform;
    const jage::test::TempDir dir = takes_project("takes-changed");
    const std::string& root = dir.path();
    const std::string file = p::join(root, "assets/body.glb");
    an::detail::ProjectAssets assets(root);
    const auto way = [&](std::string* why = nullptr) {
        an::PoseDatabase table;
        std::string error;
        const bool ok = assets.pose_database(kTableB, table, error);
        if (why != nullptr) *why = error;
        return ok && table.clips.size() == kTakes ? an::root_motion(table.clips[0], 0, 1).position.z : -1.0f;
    };
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
    JAGE_CHECK(near(way(), 1));
    const SourceCounts same;
    JAGE_CHECK(near(way(), 1) && same.now()[0] == 0);
    // another time, the same size
    const SourceCounts later;
    JAGE_CHECK(put_takes(root, 2, 43'200'000'000'000) && near(way(), 2) && later.now()[0] == 1);
    // the same size and time before the stamp settles: the content decides
    const std::int64_t ahead = (p::wall_ns() / 1'000'000'000 + 3600) * 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(file, ahead) && near(way(), 2));
    JAGE_CHECK(p::write_file(file, many_takes(3)) && p::set_modified_time(file, ahead) && near(way(), 3));
    std::string why;
    JAGE_CHECK(p::remove_file(file) && way(&why) < 0 && why.find("body.glb") != std::string::npos);
    std::printf("    without the file: %s\n", why.c_str());
    JAGE_CHECK(put_takes(root, 4) && near(way(), 4));
}

// A model file written between the look at it and its parse fails the take asked for then; the next ones read it once as it is now.
JAGE_TEST(clips, a_model_file_written_before_its_parse_fails_one_take_alone) {
    const jage::test::TempDir dir = takes_project("takes-between");
    const std::string& root = dir.path();
    an::Clip clip;
    std::string error;
    {
        an::detail::ProjectAssets first(root);
        JAGE_CHECK(first.clip(take_id(0), clip, error));
    }
    // take 0 comes from the cache, so this reader knows the file and has not parsed it
    an::detail::ProjectAssets assets(root);
    JAGE_CHECK(assets.clip(take_id(0), clip, error));
    const an::detail::ProjectAssets::Ask ask(&assets);
    JAGE_CHECK(assets.clip(take_id(0), clip, error) && put_takes(root, 2));
    JAGE_CHECK(!assets.clip(take_id(1), clip, error) && error.find("changed while it was read") != std::string::npos);
    const SourceCounts since;
    for (int k = kTakes - 1; k >= 0; --k) JAGE_CHECK(assets.clip(take_id(k), clip, error));
    const Counts counts = since.now();
    JAGE_CHECK(std::fabs(an::root_motion(clip, 0, 1).position.z - 2) < 1e-3f && counts[0] == 1 && counts[1] == 1);
}

// the reduction keeps every sample within the error target and drops the keys a straight segment carries
JAGE_TEST(clips, reduction_meets_the_error_target) {
    const an::Skeleton rig = chain_rig();
    an::ClipSource src;
    src.name = "bend";
    src.duration = 2;
    src.sample_rate = 60;
    an::BoneCurves b;
    b.bone = "upper";
    b.has_r = true;
    for (int k = 0; k <= 120; ++k) {
        const float t = static_cast<float>(k) / 60.0f;
        const an::Quat q = an::qaxis_angle({1, 0, 0}, 0.8f * std::sin(3.0f * t) + (t > 1 ? 0.0f : 0.3f * t));
        const float v[4] = {q.x, q.y, q.z, q.w};
        for (int c = 0; c < 4; ++c) b.r[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
    }
    for (auto& c : b.r) for (std::size_t k = 0; k + 1 < c.keys.size(); ++k) { const float sl = (c.keys[k + 1].value - c.keys[k].value) * 60.0f; c.keys[k].out_slope = sl; c.keys[k + 1].in_slope = sl; }
    src.bones.push_back(b);
    an::Compression settings;
    settings.position_error = 0.001f;
    const an::Clip clip = an::compress(src, settings, &rig);
    JAGE_CHECK(clip.kept_keys() < clip.source_keys / 2);
    const an::ClipBinding bind = an::bind_clip(clip, rig);
    float worst = 0;
    for (int k = 0; k <= 240; ++k) {
        const float t = static_cast<float>(k) / 120.0f;
        an::Pose p = rig.rest;
        an::sample(clip, bind, t, p);
        an::Pose want = rig.rest;
        want[1].r = an::qnormalize({b.r[0].evaluate(t), b.r[1].evaluate(t), b.r[2].evaluate(t), b.r[3].evaluate(t)});
        an::Pose pm, wm;
        rig.to_model(p, pm);
        rig.to_model(want, wm);
        worst = std::max(worst, an::length(an::sub(pm[3].t, wm[3].t)));
    }
    JAGE_CHECK(worst < 0.0025f);
}

namespace {
using Channel = jage::assets::AnimationChannel;

jage::assets::Model swing_take(int rate, float start = 0) {
    jage::assets::Model m;
    const auto rig = chain_rig();
    for (std::size_t i = 0; i < rig.names.size(); ++i) {
        auto& node = m.nodes.emplace_back();
        node.name = rig.names[i];
        node.parent = rig.parents[i];
        node.bone = true;
        if (i) m.nodes[i - 1].children.push_back(static_cast<int>(i));
    }
    m.roots = {0};
    auto& take = m.clips.emplace_back();
    take.name = "Swing";
    take.duration = 1;
    auto& turn = take.channels.emplace_back();
    turn.node = 1;
    turn.path = Channel::Path::Rotation;
    for (int i = 0; i <= rate; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(rate);
        const auto q = an::qaxis_angle({0, 0, 1}, 5 * t * t);
        turn.times.push_back(start + t);
        turn.values.insert(turn.values.end(), {q.x, q.y, q.z, q.w});
    }
    return m;
}

an::ClipSource swing_source(const jage::assets::Model& m) {
    an::ClipSource src;
    std::string error;
    JAGE_CHECK(an::clip_from_model(m, 0, src, error));
    return src;
}
}  // namespace

JAGE_TEST(clips, a_take_gets_its_rate_from_the_spacing_within_each_channel) {
    struct Row { int keys_per_second, expected; bool cubic; };
    for (const Row row : {Row{12, 36, false}, Row{15, 30, false}, Row{24, 48, false}, Row{25, 50, false},
                          Row{30, 30, false}, Row{50, 50, false}, Row{60, 60, false},
                          Row{120, 120, false}, Row{144, 72, false}, Row{240, 120, false}, Row{1, 30, false}, Row{2, 30, true}, Row{60, 60, true}}) {
        auto m = swing_take(row.keys_per_second, 123.375f);
        if (row.cubic) {
            auto& channel = m.clips.front().channels.front();
            channel.interpolation = Channel::Interpolation::CubicSpline;
            channel.values.assign(channel.times.size() * 12, 0);
            for (std::size_t k = 0; k < channel.times.size(); ++k) channel.values[k * 12 + 7] = 1;
        }
        JAGE_CHECK(swing_source(m).sample_rate == static_cast<float>(row.expected));
    }
    auto mixed = swing_take(30);
    auto& channels = mixed.clips[0].channels;
    auto& times = channels[0].times;
    times.insert(times.begin() + 1, 1.0f / 240);
    channels[0].values.resize(times.size() * 4);
    JAGE_CHECK(swing_source(mixed).sample_rate == 30);
    channels.push_back(swing_take(60, 0.003f).clips[0].channels.front());
    channels.back().node = 2;
    for (auto& t : channels.back().times) t *= 1.001f;
    JAGE_CHECK(std::abs(swing_source(mixed).sample_rate - 60.0f / 1.001f) < 0.0001f);
    auto short_take = swing_take(30);
    auto& short_turn = short_take.clips[0].channels.front();
    short_turn.times = {0, 1.0f / 30, 2.0f / 30, 2.5f / 30, 3.0f / 30, 4.0f / 30};
    short_turn.values.resize(short_turn.times.size() * 4);
    JAGE_CHECK(swing_source(short_take).sample_rate == 30);
    auto sparse = swing_take(2);
    sparse.clips[0].channels[0].times = {0, 0.98f, 1};
    JAGE_CHECK(swing_source(sparse).sample_rate == 50);
}

JAGE_TEST(clips, every_sixtieth_of_a_second_reaches_the_tip_of_a_fast_turn) {
    const auto m = swing_take(60);
    const auto rig = chain_rig();
    const auto derive = [&] { return an::compress(swing_source(m), {}, &rig); };
    const auto clip = derive();
    const auto bind = an::bind_clip(clip, rig);
    float worst = 0, previous_step = 0;
    int changes = 0;
    an::Vec3 last{};
    for (int i = 0; i <= 60; ++i) {
        const float t = static_cast<float>(i) / 60;
        an::Pose pose = rig.rest, want = rig.rest, actual, expected;
        an::sample_to_end(clip, bind, t, pose);
        want[1].r = an::qaxis_angle({0, 0, 1}, 5 * t * t);
        rig.to_model(pose, actual);
        rig.to_model(want, expected);
        const auto tip = actual.back().t;
        worst = std::max(worst, an::length(an::sub(tip, expected.back().t)));
        const float step = an::length(an::sub(tip, last));
        if (i > 1 && step > previous_step + 0.001f) ++changes;
        previous_step = step;
        last = tip;
    }
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    std::size_t bytes = 0;
    for (int i = 0; i < 100; ++i) bytes += derive().bytes();
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - start).count() / 100;
    std::printf("    Swing: %.0f Hz, %u frames, %zu track bytes, %.2f us/derivation, %.4f mm worst, %d changes\n",
                static_cast<double>(clip.sample_rate), clip.frames, bytes / 100, us, 1000.0 * static_cast<double>(worst), changes);
    JAGE_CHECK(clip.frames == 61 && worst <= an::Compression{}.position_error && changes == 59);
}

namespace {
void check_turning_points(int intervals, float hz, int stride, float expected_rate, std::uint32_t frames) {
    auto m = swing_take(1);
    auto& cd = m.clips[0];
    cd.duration = static_cast<float>(intervals) / hz;
    auto& turn = cd.channels[0];
    turn.times.clear();
    turn.values.clear();
    const auto rotation = [stride](int key) {
        const float phase = static_cast<float>(key % (2 * stride)) / static_cast<float>(stride);
        return an::qaxis_angle({0, 0, 1}, 0.4f * (1 - std::abs(1 - phase)));
    };
    for (int i = 0; i <= intervals; ++i) {
        turn.times.push_back(static_cast<float>(i) / hz);
        const auto q = rotation(i);
        turn.values.insert(turn.values.end(), {q.x, q.y, q.z, q.w});
    }
    const auto rig = chain_rig();
    const auto clip = an::compress(swing_source(m), {}, &rig);
    JAGE_CHECK(std::abs(clip.sample_rate - expected_rate) < 0.0001f && clip.frames == frames);
    JAGE_CHECK(clip.duration == turn.times.back());
    const auto bind = an::bind_clip(clip, rig);
    float worst = 0;
    for (int i = 0; i <= intervals; i += stride) {
        an::Pose pose = rig.rest, want = rig.rest, actual, expected;
        an::sample_to_end(clip, bind, turn.times[static_cast<std::size_t>(i)], pose);
        want[1].r = rotation(i);
        rig.to_model(pose, actual);
        rig.to_model(want, expected);
        worst = std::max(worst, an::length(an::sub(actual.back().t, expected.back().t)));
    }
    JAGE_CHECK(worst <= an::Compression{}.position_error);
}
}  // namespace

JAGE_TEST(clips, a_take_at_twenty_four_keeps_each_turning_point) {
    check_turning_points(24, 24, 1, 48, 49);
}

JAGE_TEST(clips, a_fractional_take_still_hits_the_last_turns_after_ten_seconds) {
    check_turning_points(300, 29.97f, 1, 59.94f, 601);
}

JAGE_TEST(clips, a_take_at_two_hundred_and_forty_keeps_every_second_key) {
    check_turning_points(240, 240, 2, 120, 121);
}

JAGE_TEST(clips, rounding_the_first_and_last_key_does_not_add_a_frame) {
    auto m = swing_take(60);
    auto& channel = m.clips[0].channels[0];
    channel.times.clear();
    channel.values.clear();
    for (int i = 0; i <= 228; ++i) {
        channel.times.push_back(123.375f + static_cast<float>(i) / 60);
        channel.values.insert(channel.values.end(), {0, 0, 0, 1});
    }
    const auto clip = an::compress(swing_source(m));
    JAGE_CHECK(clip.frames == 229 && clip.duration == channel.times.back() - channel.times.front());
}

JAGE_TEST(clips, a_thirty_hertz_take_keeps_the_same_samples) {
    auto src = swing_source(swing_take(30));
    const auto rig = chain_rig();
    const auto now = an::compress(src, {}, &rig);
    src.sample_rate = 30;
    JAGE_CHECK(an::serialize_clip(now) == an::serialize_clip(an::compress(src, {}, &rig)));
}

JAGE_TEST(clips, a_take_keeps_timeline_seconds_and_root_travel_at_both_rates) {
    auto m = swing_take(60);
    auto& cd = m.clips[0];
    cd.settings.loop = true;
    cd.settings.markers = {{0.125f, "plant.heel.L"}, {0.307f, "reach"}, {0.59f, "lift.heel.L"}};
    auto& window = cd.settings.warp.emplace_back();
    window.target = "step";
    window.start = 0.13f;
    window.end = 0.71f;
    auto& way = cd.channels.emplace_back();
    way.node = 0;
    way.times = {0, 1.007f};
    way.values = {0, 0, 0, 0, 0, 1.007f};
    const auto rig = chain_rig();
    auto src = swing_source(m);
    src.events.push_back({0.413f, "hit", 0, 0, {}});
    JAGE_CHECK(src.sample_rate == 60);
    for (const float rate : {60.0f, 30.0f}) {
        src.sample_rate = rate;
        an::import_contacts(jage::assets::ModelContacts::Find, rig, "humanoid", src);
        const auto clip = an::compress(src, {}, &rig);
        JAGE_CHECK(clip.sample_rate == rate && clip.duration == 1.007f && clip.settings.loop);
        JAGE_CHECK(clip.frames == static_cast<std::uint32_t>(rate) + 2 && an::clip_time(clip, clip.duration) == 0);
        const auto contacts = an::contacts_of(clip.markers, clip.duration, true);
        JAGE_CHECK(contacts.size() == 1 && contacts[0].from == 0.125f && contacts[0].to == 0.59f);
        JAGE_CHECK(clip.markers.size() == 3 && clip.markers[1].time == 0.307f);
        JAGE_CHECK(clip.warp.size() == 1 && clip.warp[0].start == window.start && clip.warp[0].end == window.end);
        std::vector<const an::ClipEvent*> events;
        an::events_between(clip, 0.412f, 0.413f, events);
        JAGE_CHECK(events.size() == 1 && events[0]->time == 0.413f);
        JAGE_CHECK(std::abs(an::root_motion(clip, 0.8f, 1.2f).position.z - 0.4f) < 1e-5f);
        JAGE_CHECK(!clip.motion.empty() && clip.motion.back().position.z == clip.duration);
    }
}

JAGE_TEST(clips, a_long_take_reports_the_highest_whole_rate_that_keeps_its_end) {
    auto m = swing_take(120);
    auto& cd = m.clips[0];
    cd.duration = 600;
    auto& way = cd.channels[0];
    way.node = 0;
    way.path = Channel::Path::Translation;
    way.times.clear();
    way.values.clear();
    for (int i = 0; i <= 72000; ++i) {
        way.times.push_back(static_cast<float>(i) / 120);
        way.values.insert(way.values.end(), {0, 0, i == 72000 ? 2.0f : static_cast<float>(i % 2)});
    }
    const auto src = swing_source(m);
    JAGE_CHECK(src.sample_rate == 109 && src.duration == 600);
    const auto clip = an::compress(src);
    const auto summary = an::clip_summary(clip);
    const auto* origin = summary.find("sample_rate_source");
    JAGE_CHECK(origin && origin->as_string() == "frame_limit");
    JAGE_CHECK(clip.frames == 65401 && !clip.motion.empty() && clip.motion.back().position.z == 2);
}

JAGE_TEST(clips, a_clip_document_keeps_its_own_rate) {
    an::ClipSource src;
    src.duration = 1;
    src.sample_rate = 23.5f;
    an::ClipSource read;
    std::string error;
    JAGE_CHECK(an::clip_from_json(an::clip_to_json(src), read, error));
    const auto clip = an::compress(read);
    const auto summary = an::clip_summary(clip);
    const auto* origin = summary.find("sample_rate_source");
    JAGE_CHECK(clip.sample_rate == 23.5f && clip.frames == 25 && origin && origin->as_string() == "document");
}

JAGE_TEST(clips, model_and_take_rates_survive_both_caches) {
    namespace js = jage::core::json;
    struct Row { const char* json; int rate; const char* origin; };
    for (const Row row : {Row{"{}", 60, "source"}, Row{R"({"sample_rate":48})", 48, "model"},
                          Row{R"({"sample_rate":48,"clips":{"Swing":{"sample_rate":0}}})", 60, "source"},
                          Row{R"({"sample_rate":48,"clips":{"Swing":{"sample_rate":240}}})", 240, "take"}}) {
        auto m = swing_take(60);
        jage::assets::ModelImportSettings settings;
        js::Value v;
        js::ParseError pe;
        std::string error;
        JAGE_CHECK(js::parse(row.json, v, pe) && jage::assets::parse_model_import_settings(v, settings, error));
        jage::assets::apply_model_import_settings(m, settings);
        jage::assets::Model back;
        JAGE_CHECK(jage::assets::deserialize_model(jage::assets::serialize_model(m), back));
        an::Clip clip;
        JAGE_CHECK(an::deserialize_clip(an::serialize_clip(an::compress(swing_source(back))), clip));
        const auto summary = an::clip_summary(clip);
        const auto* origin = summary.find("sample_rate_source");
        JAGE_CHECK(origin && origin->as_string() == row.origin && summary.find("sample_rate")->as_int() == row.rate);
    }
}

// Bug: a joint's turn was measured at one point, so a turn about the axis through that point was dropped.
JAGE_TEST(clips, reduction_keeps_a_turn_about_every_axis_of_a_joint) {
    const an::Skeleton rig = chain_rig();
    for (const int bone : {1, 3}) for (const an::Vec3 axis : {an::Vec3{1, 0, 0}, an::Vec3{0, 1, 0}, an::Vec3{0, 0, 1}}) {
        an::ClipSource src;
        src.duration = 2;
        src.sample_rate = 60;
        an::BoneCurves b;
        b.bone = rig.names[static_cast<std::size_t>(bone)];
        b.has_r = true;
        for (int k = 0; k <= 120; ++k) {
            const float t = static_cast<float>(k) / 60.0f;
            const an::Quat q = an::qaxis_angle(axis, 0.8f * std::sin(3.0f * t));
            const float v[4] = {q.x, q.y, q.z, q.w};
            for (int c = 0; c < 4; ++c) b.r[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
        }
        for (auto& c : b.r) for (std::size_t k = 0; k + 1 < c.keys.size(); ++k) { const float sl = (c.keys[k + 1].value - c.keys[k].value) * 60.0f; c.keys[k].out_slope = sl; c.keys[k + 1].in_slope = sl; }
        src.bones.push_back(b);
        an::Compression settings;
        settings.position_error = 0.001f;
        const an::Clip clip = an::compress(src, settings, &rig);
        const an::ClipBinding bind = an::bind_clip(clip, rig);
        float worst = 0;
        for (int k = 0; k <= 120; ++k) {
            const float t = static_cast<float>(k) / 60.0f;
            an::Pose p = rig.rest;
            an::sample(clip, bind, t, p);
            worst = std::max(worst, an::qangle(an::qmul(an::qconj(p[static_cast<std::size_t>(bone)].r), an::qaxis_angle(axis, 0.8f * std::sin(3.0f * t)))));
        }
        std::printf("    %s about (%g %g %g): %.4f rad off with %u of %u keys\n", b.bone.c_str(), static_cast<double>(axis.x), static_cast<double>(axis.y), static_cast<double>(axis.z), static_cast<double>(worst), clip.kept_keys(), clip.source_keys);
        JAGE_CHECK(worst < 0.022f);
        JAGE_CHECK(clip.kept_keys() < clip.source_keys / 2);
    }
}

// Bug: a turn was measured at the rest pose's farthest joint; about the line to it nothing moved there, while the bent arms moved by millimetres.
JAGE_TEST(clips, reduction_measures_a_turn_at_the_joints_below_where_the_take_has_them) {
    an::Skeleton rig;  // arms out to the sides at rest, the hands on the chest's own x axis
    rig.names = {"root", "chest", "arm.L", "hand.L", "arm.R", "hand.R"};
    rig.parents = {-1, 0, 1, 2, 1, 4};
    rig.rest = {an::Bone{}, an::Bone{{0, 1.3f, 0}, {}, {1, 1, 1}}, an::Bone{{0.2f, 0, 0}, {}, {1, 1, 1}}, an::Bone{{0.6f, 0, 0}, {}, {1, 1, 1}}, an::Bone{{-0.2f, 0, 0}, {}, {1, 1, 1}}, an::Bone{{-0.6f, 0, 0}, {}, {1, 1, 1}}};
    const float quarter = 1.5707964f;
    const auto posed = [&](std::size_t bone, int k) {
        const float t = static_cast<float>(k) / 30.0f;
        if (bone == 1) return an::qaxis_angle({1, 0, 0}, 0.05f * std::sin(3.0f * t) + 0.006f * std::sin(22.0f * t));
        return an::qaxis_angle({0, 1, 0}, bone == 2 ? -quarter : quarter);
    };
    an::ClipSource src;
    src.duration = 2;
    src.sample_rate = 30;
    for (const std::size_t bone : {std::size_t{1}, std::size_t{2}, std::size_t{4}}) {
        an::BoneCurves b;
        b.bone = rig.names[bone];
        b.has_r = true;
        for (int k = 0; k <= 60; ++k) {
            const an::Quat q = posed(bone, k);
            const float v[4] = {q.x, q.y, q.z, q.w};
            for (int c = 0; c < 4; ++c) b.r[c].keys.push_back(an::CurveKey{static_cast<float>(k) / 30.0f, v[c], 0, 0, false});
        }
        src.bones.push_back(b);
    }
    const an::Compression settings;
    const an::Clip clip = an::compress(src, settings, &rig);
    const an::ClipBinding bind = an::bind_clip(clip, rig);
    float worst = 0;
    for (int k = 0; k < 60; ++k) {
        an::Pose is = rig.rest, was = rig.rest, im, wm;
        an::sample(clip, bind, static_cast<float>(k) / 30.0f, is);
        for (const std::size_t bone : {std::size_t{1}, std::size_t{2}, std::size_t{4}}) was[bone].r = posed(bone, k);
        rig.to_model(is, im);
        rig.to_model(was, wm);
        for (std::size_t b = 0; b < rig.size(); ++b) worst = std::max(worst, an::length(an::sub(im[b].t, wm[b].t)));
    }
    std::printf("    a joint is at most %.3f mm off with %u of %u keys, %.1f mm asked\n", static_cast<double>(worst) * 1000, clip.kept_keys(), clip.source_keys, static_cast<double>(settings.position_error) * 1000);
    JAGE_CHECK(worst <= settings.position_error);
    JAGE_CHECK(clip.kept_keys() < clip.source_keys / 2);
}

// Bug: the joints below a squashed bone were placed by an inverse that turns after it scales, centimetres off, and every rotation key stayed.
JAGE_TEST(clips, reduction_drops_keys_under_a_squashed_bone_too) {
    an::Skeleton rig;
    rig.names = {"root", "body", "arm", "hand"};
    rig.parents = {-1, 0, 1, 2};
    rig.rest = {an::Bone{}, an::Bone{{0, 1, 0}, {}, {1, 1, 1}}, an::Bone{{0.2f, 0.3f, 0}, {}, {1, 1, 1}}, an::Bone{{0.6f, 0, 0.1f}, {}, {1, 1, 1}}};
    an::ClipSource src;
    src.duration = 2;
    src.sample_rate = 30;
    an::BoneCurves b;
    b.bone = "body";
    b.has_r = b.has_s = true;
    for (int k = 0; k <= 60; ++k) {
        const float t = static_cast<float>(k) / 30.0f, squash = 0.2f * std::sin(3.0f * t);
        const an::Quat q = an::qaxis_angle(an::normalize({1, 0.5f, 0.3f}), 0.6f + 0.5f * std::sin(1.5f * t));
        const float r[4] = {q.x, q.y, q.z, q.w}, s[3] = {1 + squash, 1 - squash, 1 + squash};
        for (int c = 0; c < 4; ++c) b.r[c].keys.push_back(an::CurveKey{t, r[c], 0, 0, false});
        for (int c = 0; c < 3; ++c) b.s[c].keys.push_back(an::CurveKey{t, s[c], 0, 0, false});
    }
    src.bones.push_back(b);
    const an::Clip clip = an::compress(src, {}, &rig);
    std::size_t turns = 0;
    for (const an::Track& track : clip.tracks) if (track.kind == 1) turns += track.frames.size();
    std::printf("    %zu of 61 rotation keys kept\n", turns);
    JAGE_CHECK(turns > 1 && turns < 40);
}

// Bug: a Blender walk kept a quarter turn on its armature (the exporter's for Y up, the import's for Z up). Both exports of
// blender_axis_rigs.py sample the same model-space poses, the armature holds no turn, and the pelvis stays at hip height.
JAGE_TEST(clips, a_blender_walk_exported_y_up_and_z_up_samples_the_same_poses_with_no_root_turn) {
    std::vector<an::Clip> yc, zc;
    an::Skeleton yr, zr;
    std::string error;
    JAGE_CHECK(an::clips_of(JAGE_ASSETS_MODEL_FIXTURES "/blender_rig_yup.fbx", yc, &yr, error) && an::clips_of(JAGE_ASSETS_MODEL_FIXTURES "/blender_rig_zup.fbx", zc, &zr, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const int arm = yr.find("Armature"), pelvis = yr.find("pelvis");
    if (yc.size() != 1 || zc.size() != 1 || yr.size() != zr.size() || yr.names != zr.names || arm < 0 || pelvis < 0) { JAGE_CHECK(false); return; }
    const an::ClipBinding yb = an::bind_clip(yc[0], yr), zb = an::bind_clip(zc[0], zr);
    bool same = std::fabs(yc[0].duration - zc[0].duration) < 1e-6f, unturned = true, hips = true;
    for (int k = 0; k <= 8; ++k) {
        const float t = yc[0].duration * static_cast<float>(k) / 8.0f;
        an::Pose yp = yr.rest, zp = zr.rest, ym, zm;
        an::sample(yc[0], yb, t, yp);
        an::sample(zc[0], zb, t, zp);
        yr.to_model(yp, ym);
        zr.to_model(zp, zm);
        for (std::size_t b = 0; b < ym.size(); ++b) same &= an::length(an::sub(ym[b].t, zm[b].t)) < 1e-4f && std::fabs(an::qdot(ym[b].r, zm[b].r)) > 1 - 1e-6f;
        unturned &= std::fabs(yp[static_cast<std::size_t>(arm)].r.w) > 1 - 1e-6f && std::fabs(zp[static_cast<std::size_t>(arm)].r.w) > 1 - 1e-6f;
        const an::Vec3 hip = ym[static_cast<std::size_t>(pelvis)].t;
        hips &= hip.y > 0.85f && hip.y < 1.0f && std::fabs(hip.x) < 1e-3f;
    }
    JAGE_CHECK(same && unturned && hips);
}

// Bug: transitioning into a state driven by time_parameter started the destination at transition.offset instead of the parameter, causing a root-motion spike and early events on the next tick.
JAGE_TEST(graphs, transition_into_time_parameter_state_starts_at_parameter_value_without_root_motion_jump) {
    const an::Skeleton rig = chain_rig();
    an::Clip run;
    run.name = "Run";
    run.duration = 1.0f;
    run.sample_rate = 10.0f;
    run.frames = 11;
    run.settings.loop = true;
    run.motion.assign(11, an::MotionFrame{{0, 0, 0}, {0, 0, 0, 1}});

    an::Clip stop_run;
    stop_run.name = "StopRunL";
    stop_run.duration = 1.0f;
    stop_run.sample_rate = 10.0f;
    stop_run.frames = 11;
    stop_run.settings.loop = false;
    stop_run.motion.resize(11);
    for (std::uint32_t i = 0; i < 11; ++i) {
        const float u = static_cast<float>(i) / 10.0f;
        stop_run.motion[i] = an::MotionFrame{{0, 0, 2.0f * u}, {0, 0, 0, 1}};
    }
    stop_run.events.push_back(an::ClipEvent{0.20f, "early_foot", 0.0f, 0, {}});
    stop_run.events.push_back(an::ClipEvent{0.39f, "step_event", 0.0f, 0, {}});

    const auto make_graph = [&](float duration, float offset, bool with_time_param, float default_time) {
        an::Graph g;
        g.name = "loco";
        g.parameters.push_back(an::Parameter{"Action", an::ParameterType::Int, 0.0f});
        g.parameters.push_back(an::Parameter{"ActionTime", an::ParameterType::Float, default_time});
        an::Motion m_run;
        m_run.name = "Run";
        m_run.clip = "0000000000000001";
        an::Motion m_stop;
        m_stop.name = "StopRunL";
        m_stop.clip = "0000000000000002";
        g.motions.push_back(m_run);
        g.motions.push_back(m_stop);
        an::Layer l;
        l.name = "Base";
        an::Machine m;
        m.name = "Base";
        m.path = "Base";
        m.states = {0, 1};
        m.default_state = 0;
        an::Transition any;
        any.destination = "Base.StopRunL";
        any.target = 1;
        any.has_exit_time = false;
        any.fixed_duration = true;
        any.duration = duration;
        any.offset = offset;
        any.can_transition_to_self = false;
        an::Condition cond;
        cond.mode = an::ConditionMode::Equals;
        cond.parameter = "Action";
        cond.param = 0;
        cond.threshold = 1.0f;
        any.conditions.push_back(cond);
        m.any_state.push_back(any);
        l.machines.push_back(m);

        an::State s_run;
        s_run.name = "Run";
        s_run.path = "Base.Run";
        s_run.motion = 0;
        s_run.root_motion = true;
        s_run.machine = 0;
        an::State s_stop;
        s_stop.name = "StopRunL";
        s_stop.path = "Base.StopRunL";
        s_stop.motion = 1;
        s_stop.root_motion = true;
        if (with_time_param) { s_stop.time_parameter = "ActionTime"; s_stop.time_param = 1; }
        s_stop.machine = 0;
        l.states.push_back(s_run);
        l.states.push_back(s_stop);
        g.layers.push_back(l);
        return g;
    };

    const an::Clip* clips[] = {&run, &stop_run};
    constexpr double kDt = 1.0 / 60.0;
    const auto has_event = [](const an::TickResult& tr, std::string_view name) {
        return std::any_of(tr.events.begin(), tr.events.end(), [&](const an::FiredEvent& e) { return e.event != nullptr && e.event->name == name; });
    };

    // 1. Blended any-state transition (duration=0.15 s) into time_parameter state: starts at ActionTime=0.38 even with non-zero offset, tick 2 moves only (0.401 - 0.380).
    for (const float offset : {0.0f, 0.15f}) {
        const an::Graph g = make_graph(0.15f, offset, true, 0.0f);
        const auto d = an::build_definition(g, offset == 0.0f ? 11u : 12u, rig, clips, {});
        an::AnimatorState st;
        an::reset(*d, st);
        JAGE_CHECK(an::set_parameter(*d, st, 0, 1.0f) && an::set_parameter(*d, st, 1, 0.38f));
        an::TickResult t1;
        an::tick(*d, st, kDt, true, t1);
        JAGE_CHECK(an::in_transition(st, 0));
        const an::StateInfo next1 = an::next_state(*d, st, 0, st.parameters);
        JAGE_CHECK(next1.valid && std::fabs(next1.normalized_time - 0.38) < 1e-4);
        JAGE_CHECK(std::fabs(t1.root.position.z) < 1e-5f && t1.events.empty());

        JAGE_CHECK(an::set_parameter(*d, st, 1, 0.401f));
        an::TickResult t2;
        an::tick(*d, st, kDt, true, t2);
        const float progress = static_cast<float>(kDt) / 0.15f;
        const float expected_z = progress * 2.0f * (0.401f - 0.38f);
        JAGE_CHECK(std::fabs(t2.root.position.z - expected_z) < 1e-4f);
        JAGE_CHECK(!has_event(t2, "early_foot") && has_event(t2, "step_event"));
        std::vector<an::PlayingClip> playing;
        an::playing_clips(*d, st, 0.5f, playing);
        const auto it = std::find_if(playing.begin(), playing.end(), [](const an::PlayingClip& pc) { return pc.clip == 1; });
        JAGE_CHECK(it != playing.end() && std::fabs(it->time - 0.5f * (0.38f + 0.401f)) < 1e-4f);
    }

    // 2. Instant transition (duration=0) into time_parameter state: starts directly at ActionTime=0.38 with no jump on tick 2.
    {
        const an::Graph g = make_graph(0.0f, 0.0f, true, 0.0f);
        const auto d = an::build_definition(g, 13, rig, clips, {});
        an::AnimatorState st;
        an::reset(*d, st);
        JAGE_CHECK(an::set_parameter(*d, st, 0, 1.0f) && an::set_parameter(*d, st, 1, 0.38f));
        an::TickResult t1;
        an::tick(*d, st, kDt, true, t1);
        JAGE_CHECK(!an::in_transition(st, 0));
        JAGE_CHECK(std::fabs(an::current_state(*d, st, 0, st.parameters).normalized_time - 0.38) < 1e-4);
        JAGE_CHECK(an::set_parameter(*d, st, 1, 0.401f));
        an::TickResult t2;
        an::tick(*d, st, kDt, true, t2);
        const float expected_z = 2.0f * (0.401f - 0.38f);
        JAGE_CHECK(std::fabs(t2.root.position.z - expected_z) < 1e-4f);
        JAGE_CHECK(!has_event(t2, "early_foot") && has_event(t2, "step_event"));
    }

    // 3. cross_fade and play (both -1 and explicit normalized_time) into a time_parameter state initialize from the parameter.
    {
        const an::Graph g = make_graph(0.15f, 0.0f, true, 0.0f);
        const auto d = an::build_definition(g, 14, rig, clips, {});
        an::AnimatorState st;
        an::reset(*d, st);
        JAGE_CHECK(an::set_parameter(*d, st, 1, 0.38f) && an::cross_fade(*d, st, 0, "StopRunL", 0.15f, true, 0.0f));
        JAGE_CHECK(std::fabs(an::next_state(*d, st, 0, st.parameters).normalized_time - 0.38) < 1e-4);
        JAGE_CHECK(an::set_parameter(*d, st, 1, 0.401f));
        an::TickResult t2;
        an::tick(*d, st, kDt, true, t2);
        const float progress = static_cast<float>(kDt) / 0.15f;
        JAGE_CHECK(std::fabs(t2.root.position.z - progress * 2.0f * (0.401f - 0.38f)) < 1e-4f);
        JAGE_CHECK(!has_event(t2, "early_foot") && has_event(t2, "step_event"));

        for (const float play_time : {-1.0f, 0.0f}) {
            an::reset(*d, st);
            JAGE_CHECK(an::set_parameter(*d, st, 1, 0.38f) && an::play(*d, st, 0, "StopRunL", play_time));
            JAGE_CHECK(std::fabs(an::current_state(*d, st, 0, st.parameters).normalized_time - 0.38) < 1e-4);
            JAGE_CHECK(an::set_parameter(*d, st, 1, 0.401f));
            an::TickResult tp;
            an::tick(*d, st, kDt, true, tp);
            JAGE_CHECK(std::fabs(tp.root.position.z - 2.0f * (0.401f - 0.38f)) < 1e-4f);
            JAGE_CHECK(!has_event(tp, "early_foot") && has_event(tp, "step_event"));
        }
    }

    // 4. Default state driven by time_parameter initializes from its parameter default on reset and lazy initial enter.
    {
        an::Graph g = make_graph(0.15f, 0.0f, true, 0.38f);
        g.layers[0].machines[0].default_state = 1;
        const auto d = an::build_definition(g, 15, rig, clips, {});
        an::AnimatorState st;
        an::reset(*d, st);
        JAGE_CHECK(std::fabs(an::current_state(*d, st, 0, st.parameters).normalized_time - 0.38) < 1e-4);
        JAGE_CHECK(an::set_parameter(*d, st, 1, 0.401f));
        an::TickResult t1;
        an::tick(*d, st, kDt, true, t1);
        JAGE_CHECK(std::fabs(t1.root.position.z - 2.0f * (0.401f - 0.38f)) < 1e-4f);
        JAGE_CHECK(!has_event(t1, "early_foot") && has_event(t1, "step_event"));

        st.layers[0].state = -1;
        st.layers[0].time = an::LoopTime{};
        st.layers[0].previous_time = an::LoopTime{};
        JAGE_CHECK(an::set_parameter(*d, st, 1, 0.38f));
        an::TickResult t_lazy;
        an::tick(*d, st, kDt, true, t_lazy);
        JAGE_CHECK(std::fabs(t_lazy.root.position.z) < 1e-5f && t_lazy.events.empty());
    }

    // 5. A normal state without time_parameter still starts at transition.offset.
    {
        const an::Graph g = make_graph(0.15f, 0.25f, false, 0.0f);
        const auto d = an::build_definition(g, 16, rig, clips, {});
        an::AnimatorState st;
        an::reset(*d, st);
        JAGE_CHECK(an::set_parameter(*d, st, 0, 1.0f));
        an::TickResult t1;
        an::tick(*d, st, kDt, true, t1);
        JAGE_CHECK(an::in_transition(st, 0) && std::fabs(an::next_state(*d, st, 0, st.parameters).normalized_time - 0.25) < 1e-4);
    }
}

// a humanoid mask's profile slots weigh the bones the animator's avatar maps them to
JAGE_TEST(graphs, a_humanoid_mask_weighs_the_bones_its_slots_map_to) {
    const an::Skeleton rig = chain_rig();
    an::Graph g;
    g.name = "masked";
    for (const char* n : {"Base", "Arms"}) {
        an::Layer l;
        l.name = n;
        an::Machine m;
        m.name = n;
        m.path = n;
        l.machines.push_back(m);
        g.layers.push_back(l);
    }
    an::AvatarMask mask;
    mask.slots = {{"LeftUpperArm", 1.0f}, {"LeftLowerArm", 0.5f}, {"Head", 1.0f}};
    const an::AvatarMask* masks[] = {nullptr, &mask};
    const std::pair<std::string, std::string> slots[] = {{"LeftUpperArm", "upper"}, {"LeftLowerArm", "lower"}};
    const auto d = an::build_definition(g, 1, rig, {}, masks, slots);
    JAGE_CHECK(d->masks.size() == 2 && d->masks[1].size() == rig.size());
    if (d->masks.size() == 2 && d->masks[1].size() == rig.size()) JAGE_CHECK(d->masks[1][0] == 0 && d->masks[1][1] == 1 && d->masks[1][2] == 0.5f && d->masks[1][3] == 0);
    bool reported = false;
    for (const std::string& i : d->issues) reported = reported || i.find("1 mask slots") != std::string::npos;
    JAGE_CHECK(reported);  // Head: the avatar maps no bone for it
}

namespace {
// a take that holds `bone` at x, with an event a quarter into its loop of 0.4 s
an::Clip holds_at(const char* name, std::uint16_t bone, float x) {
    an::Clip c;
    c.name = name;
    c.duration = 0.4f;
    c.frames = 13;
    c.bones = {"root", "upper", "lower", "tip"};
    an::Track track;
    track.bone = bone;
    track.frames = {0};
    track.values = {0, 0, 0};
    track.lo[0] = x;
    c.tracks.push_back(track);
    c.settings.loop = true;
    c.events.push_back(an::ClipEvent{0.1f, name, 0.0f, 0, {}});
    return c;
}
constexpr std::string_view kTwoLayers = R"({"format": "jage-anim-graph", "name": "two", "parameters": [], "motions": [
  {"name": "Below", "clip": "00000000000000a1"}, {"name": "Above", "clip": "00000000000000a2"}],
  "layers": [
    {"name": "Base Layer", "weight": 1, "blending": "override", "machine": {"name": "Base Layer", "default": "Below", "states": [{"name": "Below", "motion": 0}]}},
    {"name": "Arm", "weight": 1, "blending": "override", "machine": {"name": "Arm", "default": "Above", "states": [{"name": "Above", "motion": 1}]}}]})";
bool read_graph(std::string_view text, an::Graph& g) {
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    std::vector<std::string> issues;
    return jage::core::json::parse(text, v, pe) && an::graph_from_json(v, g, issues) && issues.empty();
}
}  // namespace

JAGE_TEST(system, a_scenes_pose_table_and_take_bindings_are_ready_before_its_first_tick) {
    namespace j = jage::core::json;
    const auto dir = takes_project("pose-ahead", 302);
    an::reset_system();
    an::bind_project(dir.path());
    jage::scene::Document scene;
    auto& figure = scene.create("Figure", {});
    figure.components["Transform"] = j::Value(j::Object{});
    figure.components["Animator"] = j::Value(j::Object{});
    figure.components["MotionMatcher"] = j::Value(j::Object{{"database", j::Value(jage::assets::AssetId{kTableB}.str())}});
    const auto ids = jage::scene::document_asset_ids(scene);
    JAGE_CHECK(ids.size() == 1 && ids.front() == kTableB);
    jage::core::reset();
    const SourceCounts reads;
    an::read_ahead(ids);
    const auto ahead = reads.now();
    const auto binding_ns = jage::core::latest_value("animation.bind_pose_table", false);
    {
        jage::ecs::World w;
        const auto made = jage::scene::instantiate(scene, w);
        JAGE_CHECK(made.issues.empty() && made.order.size() == 1);
        if (!made.order.empty()) {
            const auto e = made.order.front();
            jage::core::reset_frame_load_waits();
            std::int64_t tick_ns = 0;
            {
                const jage::core::FrameThread frame("pose table");
                for (int i = 0; i < 3; ++i) {
                    const auto began = jage::platform::monotonic_ns();
                    an::tick_world(w, 1.0 / 60);
                    if (i == 0) tick_ns = jage::platform::monotonic_ns() - began;
                    an::present_world(w, 1, 1.0f / 60);
                    const auto* playing = w.get_read<an::MotionMatchState>(e);
                    JAGE_CHECK(playing && playing->active && playing->clip_index >= 0);
                    JAGE_CHECK(!an::last_pose(w, e).empty());
                }
            }
            const auto waits = jage::core::frame_load_waits();
            std::printf("    302 takes, first tick %.3f ms, take bindings before tick %lld ns, frame waits %llu\n",
                        static_cast<double>(tick_ns) / 1e6, static_cast<long long>(binding_ns), static_cast<unsigned long long>(waits.count));
            JAGE_CHECK(ahead[0] == 1 && reads.now() == ahead && binding_ns >= 0);
            JAGE_CHECK(waits.count == 0);
        }
    }
    an::bind_project("");
}

JAGE_TEST(system, two_figures_share_a_late_pose_table_and_blend_from_their_playing_clips) {
    namespace p = jage::platform;
    const auto dir = takes_project("pose-late", 3);
    const auto& root = dir.path();
    an::reset_system();
    an::Avatar avatar;
    std::string error;
    an::detail::ProjectAssets files(root);
    const bool rig = files.clip_rig(take_id(0), avatar.skeleton, error);
    const int hips = avatar.skeleton.find("Hips");
    JAGE_CHECK(rig && hips >= 0);
    if (!rig || hips < 0) return;
    an::Graph graph;
    const bool parsed = read_graph(R"({"format":"jage-anim-graph","name":"base","motions":[{"name":"hold","clip":"00000000000000a1"}],
        "layers":[{"name":"Base","machine":{"name":"Base","default":"Hold","states":[{"name":"Hold","motion":0}]}}]})", graph);
    JAGE_CHECK(parsed);
    if (!parsed) return;
    graph.layers.front().mask = jage::assets::AssetId{kTakesMask}.str();
    auto clip = holds_at("hold", 1, 0.2f);
    clip.bones[1] = "Hips";
    clip.tracks.front().lo[1] = 1;
    an::PoseDatabase warm;
    JAGE_CHECK(files.pose_database(kTableB, warm, error));
    const auto tree = std::make_shared<TakesMount>(root);
    p::mount(root, tree);
    an::bind_project(root);
    an::register_clip(0xa1, clip);
    an::register_graph(0xa2, graph);
    an::register_avatar(0xa3, avatar);
    an::read_ahead(std::array<std::uint64_t, 1>{kTakesMask});
    const int mask_reads = tree->masks.load();
    JAGE_CHECK(mask_reads > 0);
    {
        jage::ecs::World w;
        const auto make = [&] {
            const auto e = w.create<an::Animator, an::MotionMatcher, jage::scene::Transform, jage::scene::LocalToWorld>();
            auto* a = w.get<an::Animator>(e);
            a->avatar.id = 0xa3;
            a->graph.id = 0xa2;
            w.get<an::MotionMatcher>(e)->database.id = kTableB;
            return e;
        };
        const auto one = make(), two = make();
        const auto step = [&] {
            const jage::core::FrameThread frame("late pose table");
            an::tick_world(w, 1.0 / 60);
            an::present_world(w, 1, 1.0f / 60);
        };
        const auto matches = [&](jage::ecs::Entity e) {
            const auto* state = w.get_read<an::MotionMatchState>(e);
            return state && state->active && state->clip_index >= 0;
        };
        const auto near = [&](jage::ecs::Entity e, float x) {
            const auto pose = an::last_pose(w, e);
            const auto i = static_cast<std::size_t>(hips);
            return i < pose.size() && std::abs(pose[i].t.x - x) < 0.03f && std::abs(pose[i].t.y - 1) < 0.03f;
        };
        jage::core::reset_frame_load_waits();
        tree->hold.store(true);
        for (int i = 0; i < 5; ++i) {
            step();
            for (const auto e : {one, two}) {
                JAGE_CHECK(!matches(e) && near(e, 0.2f));
                const auto* state = w.get_read<an::AnimatorState>(e);
                JAGE_CHECK(state && state->tick > static_cast<std::uint32_t>(i));
            }
        }
        tree->hold.store(false);
        for (const jage::test::HangDeadline limit; !matches(one) && limit.open();) {
            p::sleep_ns(1'000'000);
            step();
            JAGE_CHECK(matches(one) == matches(two));
        }
        JAGE_CHECK(matches(one) && matches(two) && tree->tables.load() == 1);
        JAGE_CHECK(near(one, 0.2f) && near(two, 0.2f));
        for (int i = 0; i < 60; ++i) step();
        JAGE_CHECK(near(one, 0) && near(two, 0));
        JAGE_CHECK(tree->masks.load() == mask_reads);
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    }
    an::bind_project("");
    p::unmount(root);
}

namespace {
struct MountedTables {
    jage::test::TempDir dir;
    std::shared_ptr<TakesMount> tree;
    jage::ecs::World world;
    jage::ecs::Entity figure;

    explicit MountedTables(bool split = false)
        : dir(takes_project("mounted-tables", 3, split)), tree(std::make_shared<TakesMount>(dir.path())) {
        an::reset_system();
        if (!split) {
            an::detail::ProjectAssets files(dir.path());
            an::PoseDatabase warm;
            std::string error;
            JAGE_CHECK(files.pose_database(kTableA, warm, error));
            JAGE_CHECK(files.pose_database(kTableB, warm, error));
        }
        tree->hidden.store(split);
        jage::platform::mount(dir.path(), tree);
        an::bind_project(dir.path());
        tree->listed.store(false);
        figure = world.create<an::Animator, an::AnimatorState, an::MotionMatcher, jage::scene::Transform, jage::scene::LocalToWorld>();
        select(kTableB);
        jage::core::reset_frame_load_waits();
    }
    ~MountedTables() {
        tree->hold.store(false);
        tree->hold_parts.store(false);
        an::bind_project("");
        jage::platform::unmount(dir.path());
    }
    void select(std::uint64_t id) { world.get<an::MotionMatcher>(figure)->database.id = id; }
    bool matches(std::uint64_t id) const {
        const auto* state = world.get_read<an::MotionMatchState>(figure);
        return state && state->active && state->database == id && state->clip_index >= 0;
    }
    void tick() {
        const jage::core::FrameThread frame("late table");
        an::tick_world(world, 1.0 / 60);
        an::present_world(world, 1, 1.0f / 60);
    }
    void await_table() {
        for (const jage::test::HangDeadline limit; !matches(kTableB) && limit.open();) {
            jage::platform::sleep_ns(1'000'000);
            tick();
        }
        JAGE_CHECK(matches(kTableB) && jage::core::frame_load_waits().count == 0);
    }
};
}  // namespace

JAGE_TEST(system, a_pack_or_a_successful_read_ahead_retries_a_missing_table) {
    enum class Retry { Growth, InFlight, ReadAhead };
    for (const auto retry : {Retry::Growth, Retry::InFlight, Retry::ReadAhead}) {
        const bool in_flight = retry == Retry::InFlight;
        MountedTables t(retry != Retry::ReadAhead);
        t.tree->miss.store(retry == Retry::ReadAhead);
        t.tree->hold_parts.store(in_flight);
        t.tick();
        if (in_flight) {
            for (const jage::test::HangDeadline limit; !t.tree->listed.load() && limit.open();) jage::platform::sleep_ns(100'000);
            JAGE_CHECK(t.tree->listed.load());
        } else {
            std::vector<std::string> issues;
            for (const jage::test::HangDeadline limit; issues.empty() && limit.open();) {
                jage::platform::sleep_ns(1'000'000);
                t.tick();
                const jage::core::FrameThread frame("table issues");
                (void)an::definition_of(t.world, t.figure, &issues);
            }
            JAGE_CHECK(!issues.empty());
        }
        JAGE_CHECK(!t.matches(kTableB));
        if (retry == Retry::ReadAhead) {
            t.tree->miss.store(false);
            an::read_ahead(std::array<std::uint64_t, 1>{kTableB});
            t.tick();
            JAGE_CHECK(t.matches(kTableB));
        } else {
            t.tree->hidden.store(false);
            t.tree->grew();
            t.tree->hold_parts.store(false);
        }
        t.await_table();
    }
}

JAGE_TEST(system, a_standalone_matcher_keeps_the_drawn_bones_while_changing_tables) {
    MountedTables t;
    an::register_skin(0x71, {"Hips"});
    an::read_ahead(std::array<std::uint64_t, 1>{kTableA});
    t.select(kTableA);
    t.tick();
    std::array<an::Mat4, 1> before{}, held{};
    JAGE_CHECK(t.matches(kTableA) && an::model_bones(t.world, t.figure, 0x71, before));
    t.tree->hold.store(true);
    t.select(kTableB);
    t.world.get<an::RootMotion>(t.figure)->delta_position.x = 1;
    t.tick();
    const auto* state = t.world.get_read<an::MotionMatchState>(t.figure);
    JAGE_CHECK(state && !state->active && !an::last_pose(t.world, t.figure).empty());
    JAGE_CHECK(t.world.get_read<an::RootMotion>(t.figure)->delta_position.x == 0);
    JAGE_CHECK(an::model_bones(t.world, t.figure, 0x71, held) && std::ranges::equal(before[0].m, held[0].m));
    t.select(kTableA);
    t.tick();
    JAGE_CHECK(t.matches(kTableA));
    t.select(kTableB);
    t.tick();
    t.tree->hold.store(false);
    t.await_table();
}

JAGE_TEST(system, explicit_animator_steps_collect_the_table_without_a_world_tick) {
    for (const bool check_target : {false, true}) {
        MountedTables t;
        const auto step = [&] {
            const jage::core::FrameThread frame("manual pose table");
            if (check_target && !an::definition_of(t.world, t.figure)) return false;
            return an::step_animator(t.world, t.figure, 1.0 / 60);
        };
        t.tree->hold.store(true);
        JAGE_CHECK(!step());
        t.tree->hold.store(false);
        for (const jage::test::HangDeadline limit; !t.matches(kTableB) && limit.open();) {
            jage::platform::sleep_ns(1'000'000);
            (void)step();
        }
        JAGE_CHECK(t.matches(kTableB) && t.tree->tables.load() == 1);
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    }
}

JAGE_TEST(graphs, a_layer_switched_off_shows_nothing_and_stands_still_until_it_is_on_again) {
    an::Graph g;
    JAGE_CHECK(read_graph(kTwoLayers, g) && g.layers.size() == 2);
    if (g.layers.size() != 2) return;
    const an::Clip below = holds_at("Below", 1, 0.25f), above = holds_at("Above", 1, 0.75f);
    const an::Clip* clips[] = {&below, &above};
    for (const bool starts_on : {true, false}) {
        g.layers[1].enabled = starts_on;
        const auto d = an::build_definition(g, 1, chain_rig(), clips, {}, {});
        an::AnimatorState s;
        an::reset(*d, s);
        JAGE_CHECK(an::layer_on(s, 1) == starts_on && an::layer_weight(s, 1) == 1);
        int fired = 0;
        const auto run = [&](int ticks) {
            fired = 0;
            for (int i = 0; i < ticks; ++i) {
                an::TickResult out;
                an::tick(*d, s, 1.0 / 60, false, out);
                for (const an::FiredEvent& e : out.events) fired += e.event != nullptr && e.event->name == "Above" ? 1 : 0;
            }
            an::Pose pose;
            an::evaluate(*d, s, 1, false, pose);
            return pose.size() == 4 ? pose[1].t.x : -1.0f;
        };
        an::set_layer(s, 1, true, 1);
        JAGE_CHECK(std::fabs(run(48) - 0.75f) < 1e-4f && fired == 2);
        const double stands = jage::core::normalized(s.layers[1].time);
        an::set_layer(s, 1, false, 1);
        JAGE_CHECK(std::fabs(run(48) - 0.25f) < 1e-4f && fired == 0 && jage::core::normalized(s.layers[1].time) == stands && an::layer_weight(s, 1) == 1);
        an::set_layer(s, 1, true, 0.5f);
        JAGE_CHECK(std::fabs(run(1) - 0.5f) < 1e-4f && an::layer_on(s, 1));
        an::set_layer(s, 0, false, 0);  // the base layer always plays
        JAGE_CHECK(an::layer_on(s, 0) && an::layer_weight(s, 0) == 1);
    }
}

JAGE_TEST(graphs, a_layer_kept_to_an_arm_moves_that_arm_with_all_that_hangs_on_it) {
    an::Skeleton rig;
    rig.names = {"pelvis", "chest", "armL", "handL", "sword", "armR"};
    rig.parents = {-1, 0, 1, 2, 3, 1};
    rig.rest.resize(6);
    an::Avatar avatar;
    avatar.profile = "humanoid";
    avatar.map = {{"Hips", "pelvis"}, {"Chest", "chest"}, {"LeftUpperArm", "armL"}, {"LeftHand", "handL"}, {"RightUpperArm", "armR"}};
    const std::string parts[] = {"left_arm"};
    JAGE_CHECK((an::body_weights(rig, avatar, parts) == std::vector<float>{0, 0, 1, 1, 1, 0}));
    // every slot of the body has a part, and every part a slot
    const an::Profile* profile = an::builtin_profile("humanoid");
    JAGE_CHECK(profile != nullptr);
    std::vector<std::string_view> found;
    if (profile != nullptr) for (const an::ProfileSlot& slot : profile->slots) {
        const std::string_view part = an::body_part(slot);
        JAGE_CHECK(!part.empty() || slot.kind == "control" || slot.kind == "root");
        if (!part.empty()) found.push_back(part);
    }
    for (const std::string_view part : an::body_parts()) JAGE_CHECK(std::ranges::find(found, part) != found.end());
}

JAGE_TEST(graphs, a_graph_that_uses_no_layer_switch_and_no_body_parts_writes_the_text_it_was_read_from) {
    an::Graph g;
    JAGE_CHECK(read_graph(kTwoLayers, g));
    const std::string plain = jage::core::json::write(an::graph_to_json(g));
    JAGE_CHECK(plain.find("enabled") == std::string::npos && plain.find("body") == std::string::npos);
    if (g.layers.size() != 2) return;
    g.layers[1].enabled = false;
    g.layers[1].body = {"left_arm"};
    an::Motion empty;
    empty.name = "Blend";
    empty.tree = true;
    g.motions.push_back(empty);
    an::Graph back;
    JAGE_CHECK(read_graph(jage::core::json::write(an::graph_to_json(g)), back) && back.layers.size() == 2 && back.motions.size() == 3);
    if (back.layers.size() == 2 && back.motions.size() == 3) JAGE_CHECK(!back.layers[1].enabled && back.layers[1].body == g.layers[1].body && back.motions[2].is_tree() && back.motions[2].children.empty());
}

// Bug: a machine that starts in a sub-state machine lost its start once the graph was written.
JAGE_TEST(graphs, a_machine_that_starts_in_a_sub_state_machine_still_does_after_a_write) {
    an::Graph g, back;
    JAGE_CHECK(read_graph(R"({"format": "jage-anim-graph", "name": "nested", "parameters": [], "motions": [], "layers": [{"name": "Base Layer", "weight": 1, "blending": "override", "machine":
        {"name": "Base Layer", "default": "Ground", "states": [{"name": "Fall"}], "machines": [{"name": "Ground", "default": "Walk", "states": [{"name": "Idle"}, {"name": "Walk"}]}]}}]})", g));
    JAGE_CHECK(g.layers.size() == 1 && g.layers[0].machines[0].default_state >= 0);
    JAGE_CHECK(read_graph(jage::core::json::write(an::graph_to_json(g)), back) && back.layers.size() == 1);
    if (g.layers.empty() || back.layers.empty() || back.layers[0].machines[0].default_state < 0) { JAGE_CHECK(false); return; }
    JAGE_CHECK(back.layers[0].states[static_cast<std::size_t>(back.layers[0].machines[0].default_state)].path == "Base Layer.Ground.Walk");
}

JAGE_TEST(graphs, a_running_state_keeps_its_place_when_its_graph_changes_around_it) {
    an::Graph g;
    JAGE_CHECK(read_graph(kTwoLayers, g));
    if (g.layers.size() != 2) return;
    const an::Clip below = holds_at("Below", 1, 0.25f), above = holds_at("Above", 1, 0.75f);
    const an::Clip* clips[] = {&below, &above};
    const auto d = an::build_definition(g, 1, chain_rig(), clips, {}, {});
    an::AnimatorState s;
    an::reset(*d, s);
    an::TickResult out;
    for (int i = 0; i < 7; ++i) an::tick(*d, s, 1.0 / 60, false, out);
    const double at = jage::core::normalized(s.layers[1].time);
    // a layer comes between, one before the running state, and the arm's weight goes down
    an::Graph next = g;
    an::Layer added = next.layers[1];
    added.name = added.machines[0].name = added.machines[0].path = "New";
    added.states[0].path = "New.Above";
    next.layers.insert(next.layers.begin() + 1, added);
    an::State first = next.layers[2].states[0];
    first.name = "First";
    first.path = "Arm.First";
    next.layers[2].states.insert(next.layers[2].states.begin(), first);
    next.layers[2].machines[0].states = {0, 1};
    next.layers[2].machines[0].default_state = 0;
    next.layers[2].weight = 0.5f;
    const auto after = an::build_definition(next, 1, chain_rig(), clips, {}, {});
    an::carry_state(g, *after, s);
    JAGE_CHECK(s.layers.size() == 3);
    if (s.layers.size() != 3) return;
    JAGE_CHECK(s.layers[2].state == 1 && jage::core::normalized(s.layers[2].time) == at && an::layer_weight(s, 2) == 0.5f && s.layers[0].state == 0);
}

// Bug: a state, a layer or a group that got another name while the game ran sent every figure in it back to the start.
JAGE_TEST(graphs, a_running_state_that_an_edit_renames_or_groups_plays_on) {
    an::Graph g;
    JAGE_CHECK(read_graph(kTwoLayers, g));
    if (g.layers.size() != 2) return;
    const an::Clip below = holds_at("Below", 1, 0.25f), above = holds_at("Above", 1, 0.75f);
    const an::Clip* clips[] = {&below, &above};
    const auto d = an::build_definition(g, 1, chain_rig(), clips, {}, {});
    const auto carried = [&](const std::function<void(an::Layer&)>& change) {
        an::AnimatorState s;
        an::reset(*d, s);
        an::TickResult out;
        for (int i = 0; i < 7; ++i) an::tick(*d, s, 1.0 / 60, false, out);
        const double at = jage::core::normalized(s.layers[1].time);
        an::Graph next = g;
        change(next.layers[1]);
        an::carry_state(g, *an::build_definition(next, 1, chain_rig(), clips, {}, {}), s);
        return s.layers.size() == 2 && at > 0 && jage::core::normalized(s.layers[1].time) == at ? s.layers[1].state : -1;
    };
    JAGE_CHECK(carried([](an::Layer& l) { l.states[0].name = "High"; l.states[0].path = "Arm.High"; }) == 0);
    JAGE_CHECK(carried([](an::Layer& l) { l.name = l.machines[0].name = l.machines[0].path = "Hand"; l.states[0].path = "Hand.Above"; }) == 0);
    const auto grouped = [](an::Layer& l) {
        l.states[0].path = "Arm.Group.Above";
        l.states[0].machine = 1;
        l.machines.push_back({.name = "Group", .path = "Arm.Group", .parent = 0, .states = {1}, .default_state = 1});
        l.states.insert(l.states.begin(), an::State{.name = "First", .path = "Arm.First", .motion = 1});
        l.machines[0].states = {0};
    };
    JAGE_CHECK(carried(grouped) == 1);
    // another one in its place is not it
    JAGE_CHECK(carried([](an::Layer& l) { l.states[0].name = "Else"; l.states[0].path = "Arm.Else"; l.states[0].motion = 0; }) == -1);
}

// Bug: a state from another version of the graph, as a correction or a load brings it, was read past the end of the list.
JAGE_TEST(graphs, a_state_past_the_end_begins_its_layer_anew) {
    an::Graph g;
    JAGE_CHECK(read_graph(kTwoLayers, g));
    if (g.layers.size() != 2) return;
    const an::Clip below = holds_at("Below", 1, 0.25f), above = holds_at("Above", 1, 0.75f);
    const an::Clip* clips[] = {&below, &above};
    const auto d = an::build_definition(g, 1, chain_rig(), clips, {}, {});
    for (std::int16_t an::AnimatorLayerState::*which : {&an::AnimatorLayerState::state, &an::AnimatorLayerState::next, &an::AnimatorLayerState::frozen_next}) {
        an::AnimatorState s;
        an::reset(*d, s);
        an::TickResult out;
        an::tick(*d, s, 1.0 / 60, false, out);
        const std::uint16_t entries = s.layers[1].entries;
        an::set_layer(s, 1, true, 0.5f);
        s.layers[1].*which = 7;
        an::Pose pose;
        an::evaluate(*d, s, 1, false, pose);
        JAGE_CHECK(pose.size() == chain_rig().size() && an::current_state(*d, s, 1, {}).valid != (which == &an::AnimatorLayerState::state));
        an::tick(*d, s, 1.0 / 60, false, out);
        const an::AnimatorLayerState& ls = s.layers[1];
        JAGE_CHECK(ls.state == 0 && ls.next == -1 && ls.frozen_next == -1 && ls.weight == 0.5f && ls.entries == entries + 1);
    }
}

// Bug: the Simulation's state asked its World for the id when it ended, so a Simulation that outlived its World read freed memory.
JAGE_TEST(system, a_simulation_that_outlives_its_world_ends_without_reading_it) {
    auto* world = new jage::ecs::World;
    auto simulation = std::make_unique<jage::sim::Simulation>(*world);
    delete world;
    simulation.reset();
}

namespace {
// A leaf bone; with `past` above 0, `at` is offset from the parent's first child's joint scaled by `past`.
struct Leaf { std::string parent, name; an::Vec3 at; float past = 0; };
struct RigEdit {
    std::string_view drop = {};
    std::vector<std::pair<std::string, std::string>> rename = {};
    std::vector<std::string> in_line = {};
    std::vector<Leaf> leaves = {};
};
// A stored avatar's rig as one skin's glTF: without `drop` and below, renamed, "<bone>.001" in line below `in_line`, leaves added.
std::string rig_gltf(const char* avatar, const RigEdit& edit = {}) {
    namespace js = jage::core::json;
    js::Value v;
    std::string error;
    an::Avatar av;
    JAGE_CHECK(an::load_json_file(std::string(JAGE_ANIMATION_FIXTURES "/") + avatar, v, error) && an::avatar_from_json(v, av, error));
    an::Skeleton& rig = av.skeleton;
    for (const auto& [from, to] : edit.rename) if (const int b = rig.find(from); b >= 0) rig.names[static_cast<std::size_t>(b)] = to;
    for (const std::string& bone : edit.in_line) {
        const int b = rig.find(bone);
        if (b < 0) continue;
        const std::size_t n = rig.size();
        an::Vec3 half{};
        for (std::size_t i = 0; i < n; ++i) if (rig.parents[i] == b) { half = an::Vec3{rig.rest[i].t.x * 0.5f, rig.rest[i].t.y * 0.5f, rig.rest[i].t.z * 0.5f}; break; }
        for (std::size_t i = 0; i < n; ++i) if (rig.parents[i] == b) { rig.parents[i] = static_cast<int>(n); rig.rest[i].t = an::sub(rig.rest[i].t, half); }
        rig.names.push_back(bone + ".001");
        rig.parents.push_back(b);
        rig.rest.push_back(an::Bone{half, {}, {1, 1, 1}});
    }
    for (const Leaf& l : edit.leaves) {
        const int b = rig.find(l.parent);
        if (b < 0) continue;
        an::Vec3 at = l.at;
        for (std::size_t i = 0; i < rig.size() && l.past > 0; ++i) if (rig.parents[i] == b) { at = an::Vec3{rig.rest[i].t.x * l.past + at.x, rig.rest[i].t.y * l.past + at.y, rig.rest[i].t.z * l.past + at.z}; break; }
        rig.names.push_back(l.name);
        rig.parents.push_back(b);
        rig.rest.push_back(an::Bone{at, {}, {1, 1, 1}});
    }
    // nodes depth first from the roots, so a bone added in line comes before the bones it now holds
    std::vector<std::size_t> order;
    std::vector<int> index(rig.size(), -1);
    const auto visit = [&](const auto& self, std::size_t i) -> void {
        if (rig.names[i] == edit.drop) return;
        index[i] = static_cast<int>(order.size());
        order.push_back(i);
        for (std::size_t k = 0; k < rig.size(); ++k) if (rig.parents[k] == static_cast<int>(i)) self(self, k);
    };
    for (std::size_t i = 0; i < rig.size(); ++i) if (rig.parents[i] < 0) visit(visit, i);
    const auto vec = [](std::initializer_list<float> xs) { js::Array a; for (const float x : xs) a.emplace_back(static_cast<double>(x)); return js::Value(std::move(a)); };
    js::Array nodes, roots, joints;
    for (const std::size_t i : order) {
        const an::Bone& b = rig.rest[i];
        js::Array children;
        for (std::size_t k = 0; k < rig.size(); ++k) if (rig.parents[k] == static_cast<int>(i) && index[k] >= 0) children.emplace_back(static_cast<std::int64_t>(index[k]));
        js::Object node{{"name", js::Value(rig.names[i])}, {"translation", vec({b.t.x, b.t.y, b.t.z})}, {"rotation", vec({b.r.x, b.r.y, b.r.z, b.r.w})}, {"scale", vec({b.s.x, b.s.y, b.s.z})}};
        if (!children.empty()) node.emplace_back("children", js::Value(std::move(children)));
        nodes.emplace_back(std::move(node));
        if (rig.parents[i] < 0) roots.emplace_back(static_cast<std::int64_t>(index[i]));
        joints.emplace_back(static_cast<std::int64_t>(index[i]));
    }
    return js::write(js::Value(js::Object{{"asset", js::Value(js::Object{{"version", js::Value("2.0")}})}, {"scene", js::Value(0)}, {"scenes", js::Value(js::Array{js::Value(js::Object{{"nodes", js::Value(std::move(roots))}})})},
                                          {"nodes", js::Value(std::move(nodes))}, {"skins", js::Value(js::Array{js::Value(js::Object{{"name", js::Value("Rig")}, {"joints", js::Value(std::move(joints))}})})}}));
}
// both sides of a rename: "<from>.L" and "<from>.R" become `to` with `left` or `right` in place of its "#"
std::vector<std::pair<std::string, std::string>> sides(std::initializer_list<std::pair<std::string, std::string>> pairs, std::string_view left = "L", std::string_view right = "R") {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [from, to] : pairs) {
        const std::size_t hash = to.find('#');
        out.emplace_back(from + ".L", std::string(to).replace(hash, 1, left));
        out.emplace_back(from + ".R", std::string(to).replace(hash, 1, right));
    }
    return out;
}
}  // namespace

// A skinned model's import checks its rig against the humanoid profile: rigs of three naming styles, the UE5 Mannequin and correctly
// mapped rigs with common names pass; a rig without its left hand, a shifted arm and a declared body without hips are issues.
JAGE_TEST(rigs, a_skinned_model_imports_with_its_rig_check_and_a_rig_without_a_hand_is_an_issue_of_the_asset) {
    namespace p = jage::platform;
    namespace as = jage::assets;
    jage::jobs::start();
    {
        const jage::test::TempDir root_dir("animation-rig-check", false);
        const std::string& root = root_dir.path();
        const std::string dir = p::join(root, "assets/characters");
        JAGE_CHECK(p::create_directories(dir));
        const auto put = [&](const std::string& name, const std::string& text) { JAGE_CHECK(p::write_text(p::join(dir, name + ".gltf"), text)); };
        const char* rigs[] = {"suffix-rig", "numbered-rig", "prefix-rig"};
        for (const char* g : rigs) put(g, rig_gltf(("naming-rigs/" + std::string(g) + ".avatar.json").c_str()));
        for (const char* f : {"ue5-mannequin-apose.gltf", "ue5-mannequin-apose.bin"}) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(std::string(JAGE_ANIMATION_FIXTURES "/ue5-mannequin/") + f, bytes) && p::write_file(p::join(dir, f), bytes));
        }
        const char* human = "naming-rigs/suffix-rig.avatar.json";
        put("handless", rig_gltf(human, {.drop = "B-hand.L"}));
        // twist helpers beside the hand: no digits so the arm maps as it is
        put("twisted", rig_gltf(human, {.leaves = {{"B-forearm.L", "B-forearm.LTwist01", {0, 0.1f, 0}}, {"B-forearm.L", "B-forearm.LTwist02", {0, 0.2f, 0}}}}));
        // a cuff reaches past the wrist but the named hand still wins
        put("padded", rig_gltf(human, {.leaves = {{"B-forearm.L", "B-cuff.L", {0.03f, 0, 0.03f}, 1.15f}}}));
        // bug: "arm" and "leg" matched inside forearm, lowerarm and upleg, a side's hip named the hips: correct rigs failed
        put("upper-lower", rig_gltf(human, {.rename = sides({{"B-upperArm", "upper_arm.#"}, {"B-forearm", "lower_arm.#"}, {"B-thigh", "upper_leg.#"}, {"B-shin", "lower_leg.#"}})}));
        put("leg-shin", rig_gltf(human, {.rename = sides({{"B-thigh", "Leg_#"}, {"B-shin", "Shin_#"}})}));
        put("hip-knee", rig_gltf(human, {.rename = sides({{"B-thigh", "#Hip"}, {"B-shin", "#Knee"}, {"B-foot", "#Ankle"}}, "Left", "Right")}));
        // numbered joints divide the arm into shorter segments
        put("rigify", rig_gltf(human, {.rename = {{"B-upperArm.L", "DEF-upper_arm.L"}, {"B-forearm.L", "DEF-forearm.L"}, {"B-hand.L", "DEF-hand.L"}}, .in_line = {"DEF-upper_arm.L", "DEF-forearm.L"}}));
        // a skinned prop: its line is kept, no issue; declared a humanoid by the import setting rig, it is one
        const std::string flag = R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "Pole", "children": [1]}, {"name": "Cloth", "translation": [0, 1, 0]}], "skins": [{"joints": [0, 1]}]})";
        put("flag", flag);
        put("declared", flag);
        JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "c11b0000000000d1", "path": "characters/declared.gltf", "licence": "proprietary", "settings": {"rig": "humanoid"}}]})"));
        as::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        struct Rig { bool ok = false, body = false; std::string line = "no rig line"; };
        const auto rig_of = [&](const std::string& name) {
            Rig out;
            const auto r = db.find_path("characters/" + name + ".gltf");
            const jage::core::json::Value* rig = r != nullptr ? r->metadata.find("rig") : nullptr;
            if (rig == nullptr) return out;
            out.ok = rig->find("ok") != nullptr && rig->find("ok")->as_bool();
            out.body = rig->find("body") != nullptr && rig->find("body")->as_bool();
            if (rig->find("line") != nullptr) out.line = rig->find("line")->as_string();
            std::printf("    %s: %s%s\n", name.c_str(), out.line.c_str(), out.body ? "" : " (no body)");
            return out;
        };
        for (const char* ok : {"suffix-rig", "numbered-rig", "prefix-rig", "ue5-mannequin-apose", "twisted", "upper-lower", "leg-shin", "hip-knee"}) {
            const Rig r = rig_of(ok);
            JAGE_CHECK(r.ok && r.body && r.line.starts_with("Rig: humanoid ok (") && r.line.ends_with(" slots)"));
        }
        const std::string expected = "Rig: expected a humanoid skeleton such as the UE5 Mannequin; ";
        const Rig handless = rig_of("handless"), padded = rig_of("padded"), rigify = rig_of("rigify"), prop = rig_of("flag"), declared = rig_of("declared");
        JAGE_CHECK(!handless.ok && handless.line == expected + "slot LeftHand not found below B-forearm.L");
        JAGE_CHECK(padded.ok && rigify.ok);
        JAGE_CHECK(!prop.ok && !prop.body && prop.line.starts_with(expected + "no hips"));
        JAGE_CHECK(!declared.ok && declared.body && declared.line == prop.line);
        std::vector<std::string> issues;
        for (const as::Issue& i : db.issues()) issues.push_back(i.path);
        std::sort(issues.begin(), issues.end());
        JAGE_CHECK((issues == std::vector<std::string>{"characters/declared.gltf", "characters/handless.gltf"}));
    }
    jage::jobs::stop();
}

JAGE_TEST(clips, a_glb_weight_track_still_drives_the_channel_by_name_between_frames) {
    namespace asset = jage::assets;
    asset::Model model;
    auto& p = model.meshes.emplace_back().primitives.emplace_back();
    p.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    p.indices = {0, 1, 2};
    p.shapes = {{"Fold", 0.5f, 0, {{0, {0, 0.1f, 0}, {}, {}}}}, {"Fold", 1, 0, {{0, {0.1f, 0.1f, 0}, {}, {}}}}};
    model.nodes.emplace_back().mesh = 0;
    model.roots.push_back(0);
    auto& take = model.clips.emplace_back();
    take.name = "Turn";
    take.duration = 1;
    auto& c = take.channels.emplace_back();
    c.path = asset::AnimationChannel::Path::Weights;
    c.node = 0;
    c.shape = "Fold";
    c.times = {0, 1};
    c.values = {0, 1};
    asset::Model back;
    std::string error;
    an::ClipSource source;
    JAGE_CHECK(asset::load_gltf(asset::save_glb(model), "", back, error) && an::clip_from_model(back, 0, source, error));
    JAGE_CHECK(source.properties.size() == 1 && source.properties[0].path == ":BlendShapes.Fold");
    if (source.properties.empty()) return;
    JAGE_CHECK(std::fabs(source.properties[0].curve.evaluate(0.75f) - 0.75f) < 1e-5f);
}
