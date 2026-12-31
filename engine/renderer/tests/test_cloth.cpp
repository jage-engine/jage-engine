#include "jage/jobs/jobs.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "velocity_reader.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace rn = jage::renderer;
using jage::schema::Vec3;
using jage::scene::Mat4;

namespace {
jage::assets::MeshPrimitive grid(unsigned w, unsigned h, bool cape) {
    jage::assets::MeshPrimitive m;
    for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
        const float u = static_cast<float>(x) / static_cast<float>(w - 1), v = static_cast<float>(y) / static_cast<float>(h - 1);
        m.positions.push_back({u - 0.5f, 0.5f - v, cape ? 0.17f : 0.0f});
        m.uv0.push_back({u, v});
        m.colors.push_back({(cape ? y : x) == 0 ? 1.0f : 0.0f, 0, 0, 1});
        if (cape) {
            m.joints.insert(m.joints.end(), {0, 1, 0, 0});
            m.weights.insert(m.weights.end(), {1 - u, u, 0, 0});
        }
        const unsigned i = y * w + x;
        if (x + 1 < w && y + 1 < h) m.indices.insert(m.indices.end(), {i, i + w, i + 1, i + 1, i + w, i + w + 1});
    }
    return m;
}

float stride(int i) { return std::sin(static_cast<float>(i) * 0.2f); }
}

JAGE_TEST(cloth, a_running_cape_clears_the_posed_capsule) {
    const auto mesh = grid(13, 16, true);
    rn::ClothAsset c;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(mesh, c));
    float clearance = 10;
    for (int i = 0; i < 180; ++i) {
        const float x = 0.085f * stride(i), y = 0.03f * stride(2 * i);
        const Mat4 bones[] = {Mat4::translation(x, y, 0.1f), Mat4::translation(x, -y, 0.1f)};
        const rn::ClothCapsule body{{x, -0.3f, 0}, {x, 0.25f, 0}, 0.21f};
        JAGE_CHECK(surface.update(c, bones, {&body, 1}, {0, 0, -6}, {0, -9.81f, 0}, i / 60.0, 3));
        for (auto v : surface.mesh().positions)
            clearance = std::min(clearance, std::hypot(v.x - x, v.y - std::clamp(v.y, body.a.y, body.b.y), v.z) - body.radius);
    }
    std::printf("minimum capsule clearance %.5f m\n", static_cast<double>(clearance));
    JAGE_CHECK(clearance >= c.thickness - 0.0001f);
}

JAGE_TEST(cloth, a_cape_trails_behind_a_runner_and_hangs_again_when_he_stands) {
    const auto mesh = grid(13, 16, true);
    rn::ClothAsset c;
    const Mat4 bones[2] = {};
    const auto lift = [&](const rn::ClothSurface& surface, float& longest) {
        const auto& p = surface.mesh().positions;
        const auto top = p[6], hem = p[15 * 13 + 6];
        longest = std::max(longest, std::hypot(hem.x - top.x, hem.y - top.y, hem.z - top.z));
        return std::atan2(top.z - hem.z, top.y - hem.y) * 57.29578f;
    };
    float trailing[2]{}, longest = 0;
    for (const int hz : {60, 30}) {
        rn::ClothSurface surface;
        JAGE_CHECK(surface.bind(mesh, c));
        const float rate = static_cast<float>(hz);
        int i = 0;
        for (; i < 3 * hz; ++i) JAGE_CHECK(surface.update(c, bones, {}, {}, {0, -9.81f, 0}, i / static_cast<double>(hz), 3, 8, Mat4::translation(0, 0, -5 / rate)));
        trailing[hz == 30] = lift(surface, longest);
        // a jump takes the cloth along as it hangs
        const auto before = surface.mesh().positions;
        JAGE_CHECK(surface.update(c, bones, {}, {}, {0, -9.81f, 0}, i++ / static_cast<double>(hz), 3, 8, Mat4::translation(0, 0, -40)));
        float carried = 0;
        for (std::size_t k = 0; k < before.size(); ++k) carried = std::max(carried, std::abs(surface.mesh().positions[k].z - before[k].z));
        JAGE_CHECK(carried < 6 / rate);
        for (int k = 0; k < 6 * hz; ++k, ++i) JAGE_CHECK(surface.update(c, bones, {}, {}, {0, -9.81f, 0}, i / static_cast<double>(hz), 3));
        float still = 0;
        JAGE_CHECK(std::abs(lift(surface, still)) < 2);
    }
    std::printf("a cape behind a runner at 5 m/s: %.1f degrees at 60 Hz, %.1f at 30 Hz, %.3f of its length\n",
                static_cast<double>(trailing[0]), static_cast<double>(trailing[1]), static_cast<double>(longest));
    JAGE_CHECK(trailing[0] > 30 && trailing[0] < 80 && std::abs(trailing[0] - trailing[1]) < 5 && longest < 1.05f);
}

// The air lifts a cape by its weight a square metre, behind a runner and in the wind.
JAGE_TEST(cloth, a_heavy_cape_flies_lower_than_a_light_one) {
    const auto mesh = grid(13, 16, true);
    const Mat4 bones[2] = {};
    const auto flies = [&](float weight, float speed, float wind) {
        rn::ClothAsset c;
        c.gust = 0;
        if (weight > 0) c.weight = weight;
        rn::ClothSurface surface;
        JAGE_CHECK(surface.bind(mesh, c));
        float angle = 0;
        for (int i = 0; i < 300; ++i) {
            JAGE_CHECK(surface.update(c, bones, {}, {0, 0, wind}, {0, -9.81f, 0}, i / 60.0, 3, 8, Mat4::translation(0, 0, speed / 60)));
            const auto top = surface.mesh().positions[6], hem = surface.mesh().positions[15 * 13 + 6];
            if (i >= 180) angle += std::atan2(top.z - hem.z, top.y - hem.y) * 57.29578f / 120;
        }
        return std::abs(angle);
    };
    const float runs[] = {flies(0.2f, -5, 0), flies(0.8f, -5, 0), flies(2.4f, -5, 0)}, blown[] = {flies(0.8f, 0, 4), flies(2.4f, 0, 4)};
    std::printf("behind a runner at 5 m/s: %.1f degrees at 0.2 kg a square metre, %.1f at 0.8, %.1f at 2.4; in a wind of 4 m/s %.1f at 0.8, %.1f at 2.4\n",
                static_cast<double>(runs[0]), static_cast<double>(runs[1]), static_cast<double>(runs[2]), static_cast<double>(blown[0]), static_cast<double>(blown[1]));
    JAGE_CHECK(runs[0] > runs[1] + 5 && runs[1] > runs[2] + 5 && blown[0] > 1.5f * blown[1]);
    JAGE_CHECK(runs[1] == flies(0, -5, 0));
    rn::ClothSurface none;
    rn::ClothAsset nothing;
    nothing.weight = 0;
    JAGE_CHECK(!none.bind(mesh, nothing));
}

// In a walk a cape hangs close to the back and goes on swinging with the steps; two seconds after the stop it is calm.
JAGE_TEST(cloth, a_walkers_cape_hangs_down_and_swings_with_his_steps) {
    const auto mesh = grid(13, 16, true);
    rn::ClothAsset c;
    c.damping = 1.5f;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(mesh, c));
    const auto behind = [&] {
        const auto top = surface.mesh().positions[6], hem = surface.mesh().positions[15 * 13 + 6];
        return std::atan2(top.z - hem.z, top.y - hem.y) * 57.29578f;
    };
    float mean = 0, low = 90, high = -90, calm = 0;
    for (int i = 0; i < 600; ++i) {
        const bool walks = i < 360;
        // 1.45 m/s with the bob and the push of two steps a second
        const float at = static_cast<float>(i) * 0.2094395f, bob = walks ? 0.02f * std::cos(at) : 0.02f, push = walks ? 0.012f * std::sin(at) : 0.0f;
        const Mat4 bones[] = {Mat4::translation(0, bob, push), Mat4::translation(0, bob, push)};
        JAGE_CHECK(surface.update(c, bones, {}, {}, {0, -9.81f, 0}, i / 60.0, 3, 8, walks ? Mat4::translation(0, 0, -1.45f / 60) : Mat4{}));
        const float angle = behind();
        if (i >= 180 && walks) {
            mean += angle / 180;
            low = std::min(low, angle);
            high = std::max(high, angle);
        }
        if (i >= 480) calm = std::max(calm, std::abs(angle));
    }
    std::printf("a cape behind a walker: %.1f degrees, swings by %.1f, %.2f two seconds after the stop\n", static_cast<double>(mean), static_cast<double>(high - low), static_cast<double>(calm));
    JAGE_CHECK(mean > 5 && mean < 16 && high - low > 1 && calm < 4);
}

// A character that turns round in one frame takes its cape along; at a hundredth of a metre a unit the cape still trails a runner.
JAGE_TEST(cloth, a_cape_goes_along_when_its_wearer_turns_round_in_a_frame) {
    const auto mesh = grid(13, 16, true);
    rn::ClothAsset c;
    const Mat4 bones[2] = {};
    for (const int hz : {60, 30}) {
        for (const float degrees : {180.0f, 120.0f, 40.0f}) {
            rn::ClothSurface surface;
            JAGE_CHECK(surface.bind(mesh, c));
            int i = 0;
            for (; i < 2 * hz; ++i) JAGE_CHECK(surface.update(c, bones, {}, {}, {0, -9.81f, 0}, i / static_cast<double>(hz), 3));
            float shortest = 1, longest = 1;
            for (int k = 0; k < hz; ++k, ++i) {
                // a quick turn that the cloth feels ripples through it for a moment
                if (degrees < 60 && k == hz / 2) shortest = longest = 1;
                JAGE_CHECK(surface.update(c, bones, {}, {}, {0, -9.81f, 0}, i / static_cast<double>(hz), 3, 8, k == 0 ? Mat4::rotation({0, std::sin(degrees * 0.00872665f), 0, std::cos(degrees * 0.00872665f)}) : Mat4{}));
                const auto& p = surface.mesh().positions;
                for (std::size_t v = 0; v + 1 < p.size(); ++v) if (v % 13 != 12) {
                    const float share = std::hypot(p[v + 1].x - p[v].x, p[v + 1].y - p[v].y, p[v + 1].z - p[v].z) * 12;
                    shortest = std::min(shortest, share);
                    longest = std::max(longest, share);
                }
            }
            std::printf("    %.0f degrees in a frame at %d Hz: a thread of the weave measures %.3f to %.3f of its length\n", static_cast<double>(degrees), hz, static_cast<double>(shortest), static_cast<double>(longest));
            JAGE_CHECK(shortest > 0.6f && longest < 1.3f);
        }
    }
    rn::ClothSurface small;
    auto cm = mesh;
    for (auto& v : cm.positions) v = {v.x * 100, v.y * 100, v.z * 100};
    c.max_distance = 100;
    JAGE_CHECK(small.bind(cm, c));
    for (int i = 0; i < 90; ++i) JAGE_CHECK(small.update(c, bones, {}, {}, {0, -981, 0}, i / 30.0, 3, 8, Mat4::translation(0, 0, -500.0f / 30), {}, 0.01f));
    const auto& p = small.mesh().positions;
    std::printf("    in centimetres: the hem trails %.1f\n", static_cast<double>(p[6].z - p[15 * 13 + 6].z));
    JAGE_CHECK(p[6].z - p[15 * 13 + 6].z > 40);
}

JAGE_TEST(cloth, capsules_fit_the_skin_and_a_cape_in_a_wind_from_behind_stays_outside) {
    // a chest wider than deep on joint 0, a neck on 1, an arm on 2 with a hand on 3 and a finger on 4
    std::vector<std::vector<jage::assets::SkinSpot>> skin(5);
    const auto tube = [&](std::size_t joint, Vec3 at, Vec3 half, int side) {
        for (int i = 0; i <= 20; ++i) for (int k = 0; k < 48; ++k) {
            const float t = static_cast<float>(i) * 0.1f - 1, r = static_cast<float>(k) * 0.1308997f, u = std::cos(r), v = std::sin(r);
            skin[joint].push_back({side == 1 ? jage::assets::Vec3{at.x + half.x * u, at.y + half.y * t, at.z + half.z * v} : jage::assets::Vec3{at.x + half.x * t, at.y + half.y * u, at.z + half.z * v}, 1});
        }
    };
    tube(0, {0, 1.2f, 0}, {0.18f, 0.2f, 0.11f}, 1);
    tube(1, {0, 1.5f, 0}, {0.05f, 0.08f, 0.05f}, 1);
    tube(2, {0.45f, 1.35f, 0}, {0.25f, 0.045f, 0.045f}, 0);
    tube(3, {0.77f, 1.35f, 0}, {0.07f, 0.04f, 0.015f}, 0);
    tube(4, {0.86f, 1.35f, 0}, {0.02f, 0.008f, 0.008f}, 0);
    const int parents[] = {-1, 0, 0, 2, 3};
    const Mat4 bind[] = {Mat4::translation(0, -1, 0), Mat4{}, Mat4{}, Mat4{}, Mat4{}};
    const auto caps = rn::fit_cloth_capsules(skin, parents, bind);
    for (const auto& c : caps)
        std::printf("joint %u: %.3f %.3f %.3f to %.3f %.3f %.3f radius %.3f\n", c.joint, static_cast<double>(c.a.x), static_cast<double>(c.a.y), static_cast<double>(c.a.z),
                    static_cast<double>(c.b.x), static_cast<double>(c.b.y), static_cast<double>(c.b.z), static_cast<double>(c.radius));
    JAGE_CHECK(caps.size() == 6 && caps[2].joint == 0 && caps[3].joint == 1 && caps[4].joint == 2 && caps[5].joint == 3);
    if (caps.size() != 6) return;
    JAGE_CHECK(std::abs(caps[0].radius - 0.11f) < 0.01f);
    JAGE_CHECK(std::abs(caps[4].radius - 0.045f) < 0.005f && std::abs(std::abs(caps[4].b.x - caps[4].a.x) - 0.41f) < 0.03f);

    // an arm along x with its elbow at 0.5 m: both capsules round the joint, so it is as thick bent as straight
    std::vector<std::vector<jage::assets::SkinSpot>> arm(2);
    for (int i = 0; i <= 20; ++i) for (int k = 0; k < 48; ++k) for (const int side : {0, 1}) {
        const float r = static_cast<float>(k) * 0.1308997f;
        arm[static_cast<std::size_t>(side)].push_back({{0.2f + 0.3f * (static_cast<float>(side) + static_cast<float>(i) * 0.05f), 1.4f + 0.045f * std::cos(r), 0.045f * std::sin(r)}, 1});
    }
    const int arm_parents[] = {-1, 0};
    const Mat4 arm_bind[] = {Mat4::translation(-0.2f, -1.4f, 0), Mat4::translation(-0.5f, -1.4f, 0)};
    const auto bent = rn::fit_cloth_capsules(arm, arm_parents, arm_bind);
    JAGE_CHECK(bent.size() == 2);
    if (bent.size() != 2) return;
    std::printf("upper arm to %.3f, lower arm from %.3f of its elbow\n", static_cast<double>(std::max(bent[0].a.x, bent[0].b.x) - 0.3f), static_cast<double>(std::min(bent[1].a.x, bent[1].b.x)));
    JAGE_CHECK(std::max(bent[0].a.x, bent[0].b.x) > 0.299f && std::min(bent[1].a.x, bent[1].b.x) < 0.001f);

    auto cape = grid(13, 16, true);
    for (auto& v : cape.positions) v = {v.x * 0.5f, 1.38f + (v.y - 0.5f), -0.2f};
    rn::ClothAsset c;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(cape, c));
    std::vector<rn::ClothCapsule> body;
    const Mat4 bones[2] = {};
    float inside = 1;
    for (int i = 0; i < 300; ++i) {
        body.clear();
        for (const auto& cap : caps) {
            const float up = cap.joint == 0 ? 1.0f : 0.0f;
            body.push_back({{cap.a.x, cap.a.y + up, cap.a.z}, {cap.b.x, cap.b.y + up, cap.b.z}, cap.radius});
        }
        JAGE_CHECK(surface.update(c, bones, body, {2.5f, 0, 4.33f}, {0, -9.81f, 0}, i / 60.0, 3, 8, Mat4::translation(0, 0, 1.4f / 60)));
        for (const auto& v : surface.mesh().positions) if (v.y > 1.1f && v.y < 1.3f) inside = std::min(inside, std::hypot(v.x / 0.18f, v.z / 0.11f));
    }
    std::printf("closest to the chest's middle %.3f of its skin\n", static_cast<double>(inside));
    JAGE_CHECK(inside > 0.95f);
}

JAGE_TEST(cloth, a_fast_arm_takes_the_cloth_along_and_never_passes_through) {
    auto mesh = grid(25, 31, false);
    for (std::size_t i = 0; i < mesh.colors.size(); ++i) mesh.colors[i].x = i < 25 ? 1.0f : 0.0f;
    rn::ClothAsset c;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(mesh, c));
    float hem = 0;
    for (int i = 0; i < 300; ++i) {
        // 6 m/s, then still: 0.1 m a picture against a radius of 0.05 m
        const float z = -0.26f + 0.1f * static_cast<float>(std::clamp(i - 30, 0, 6));
        const rn::ClothCapsule arm{{-0.6f, -0.2f, z}, {0.6f, -0.2f, z}, 0.05f};
        JAGE_CHECK(surface.update(c, {}, {&arm, 1}, {}, {0, -9.81f, 0}, i / 60.0, 3));
        hem = surface.mesh().positions.back().z;
    }
    std::printf("the hem hangs at %.3f m, the arm holds at 0.340 m\n", static_cast<double>(hem));
    JAGE_CHECK(hem > 0.34f);
}

JAGE_TEST(cloth, pins_track_the_blended_pose_within_a_tenth_of_a_millimetre) {
    const auto mesh = grid(11, 12, true);
    rn::ClothAsset c;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(mesh, c));
    float error = 0;
    for (int i = 0; i < 90; ++i) {
        const float x = 0.2f * stride(i);
        const Mat4 bones[] = {Mat4::translation(x, 0, 0), Mat4::translation(-x, x, 0)};
        JAGE_CHECK(surface.update(c, bones, {}, {5, 0, 1}, {0, -9.81f, 0}, i / 90.0, i < 30 ? 1.0f : i < 60 ? 25.0f : 200.0f));
        JAGE_CHECK(surface.sleeping() == (i >= 60));
        for (unsigned j = 0; j < 11; ++j) {
            const auto v = surface.mesh().positions[j];
            const float u = mesh.uv0[j].x;
            error = std::max(error, std::hypot(v.x - mesh.positions[j].x - (1 - 2 * u) * x, v.y - 0.5f - u * x, v.z - 0.17f));
        }
    }
    std::printf("maximum pin error %.7f m\n", static_cast<double>(error));
    JAGE_CHECK(error < 0.0001f);
}

JAGE_TEST(cloth, a_steady_wind_drives_a_repeatable_flag_cycle_then_calm_sleeps_and_a_gust_wakes_it) {
    rn::ClothAsset c;
    c.gust = 0;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(grid(16, 10, false), c));
    float wave[240]{}, lo = 10, hi = -10, repeat = 10;
    for (int i = 0; i < 600; ++i) {
        JAGE_CHECK(surface.update(c, {}, {}, {4, 0, 8}, {0, -9.81f, 0}, i / 60.0, 2));
        if (i >= 360) wave[i - 360] = surface.mesh().positions.back().z;
        if (i >= 480) {
            lo = std::min(lo, wave[i - 360]);
            hi = std::max(hi, wave[i - 360]);
        }
    }
    int period = 0;
    for (int lag = 12; lag <= 90; ++lag) {
        float error = 0;
        for (int i = 120; i < 240; ++i) error = std::max(error, std::abs(wave[i] - wave[i - lag]));
        if (error < repeat) { repeat = error; period = lag; }
    }
    std::printf("steady flag peak to peak %.5f m, repeat after %d frames, error %.5f m\n",
                static_cast<double>(hi - lo), period, static_cast<double>(repeat));
    JAGE_CHECK(hi - lo > 0.01f && repeat < (hi - lo) * 0.1f);
    const auto& m = surface.mesh();
    JAGE_CHECK(m.normals.size() == m.positions.size() && m.tangents.size() == m.positions.size());
    const auto n = m.normals.back();
    const auto t = m.tangents.back();
    JAGE_CHECK(std::abs(n.x * t.x + n.y * t.y + n.z * t.z) < 0.001f && std::abs(n.z) < 0.99999f);
    float motion = 0;
    for (int i = 600; i < 1200; ++i) {
        const auto previous = m.positions;
        JAGE_CHECK(surface.update(c, {}, {}, {}, {0, -9.81f, 0}, i / 60.0, 2));
        if (i >= 1140) for (std::size_t j = 0; j < previous.size(); ++j) {
            const auto v = m.positions[j], u = previous[j];
            motion = std::max(motion, std::hypot(v.x - u.x, v.y - u.y, v.z - u.z));
        }
    }
    std::printf("last calm second max frame travel %.7f m\n", static_cast<double>(motion));
    JAGE_CHECK(surface.sleeping());
    JAGE_CHECK(surface.update(c, {}, {}, {1, 0, 5}, {0, -9.81f, 0}, 20.0, 2));
    JAGE_CHECK(!surface.sleeping());
}

JAGE_TEST(cloth, a_thousand_simulated_vertices) {
    rn::ClothAsset c;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(grid(41, 25, false), c));
    using Clock = std::chrono::steady_clock;
    const auto step = [&](int i) { return surface.update(c, {}, {}, {6, 0, 1}, {0, -9.81f, 0}, i / 60.0, 2); };
    for (int i = 0; i < 60; ++i) JAGE_CHECK(step(i));
    const auto start = Clock::now();
    for (int i = 60; i < 240; ++i) JAGE_CHECK(step(i));
    std::printf("1000 free + 25 fixed, 180 frames mean %.3f us\n", std::chrono::duration<double, std::micro>(Clock::now() - start).count() / 180);
    JAGE_CHECK(!surface.sleeping() && surface.mesh().positions.size() == 1025);
}

JAGE_TEST(cloth, the_derived_region_preserves_vertex_colours_and_rejects_bad_paint_and_faces) {
    auto mesh = grid(5, 6, false);
    const auto bytes = jage::assets::serialize_mesh_blob(jage::assets::build_lod_chain(mesh, {}));
    jage::assets::MeshBlob blob;
    JAGE_CHECK(jage::assets::deserialize_mesh_blob(bytes, blob));
    if (blob.lods.empty()) return;
    rn::ClothAsset c;
    const auto& derived = blob.lods.front().mesh;
    JAGE_CHECK(rn::pin_weight(c, derived, 0) == 1 && rn::pin_weight(c, derived, 1) == 0);
    c.channel = 1;
    JAGE_CHECK(rn::pin_weight(c, derived, 0) == 0);
    c.pins = {1};
    rn::ClothSurface surface;
    JAGE_CHECK(!surface.bind(derived, c));
    c.pins.resize(mesh.positions.size(), 0.0f);
    JAGE_CHECK(surface.bind(derived, c));
    c.pins[0] = 2;
    JAGE_CHECK(!surface.bind(derived, c));
    c.pins.clear();
    mesh.indices[0] = 99;
    JAGE_CHECK(!surface.bind(mesh, c));
    JAGE_CHECK(!surface.bind({}, c));
}

static void flag_motion(std::unique_ptr<jage::rhi::Device> dev) {
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*dev);
    std::string error;
    if (!renderer->init(error)) { JAGE_CHECK(false); return; }
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.region = grid(16, 10, false);
    asset.region.bounds_min = {-0.5f, -0.5f, 0};
    asset.region.bounds_max = {0.5f, 0.5f, 0};
    renderer->bind_mesh(43, renderer->meshes().add_primitive("cloth/flag", asset.region));
    renderer->bind_cloth(asset);
    rn::MaterialAsset material;
    material.shader = "Flat";
    renderer->bind_material(44, renderer->materials().add("cloth/flat", material.record(), "Flat", false, false));
    auto reader = std::make_unique<rn::test::VelocityReader>(*dev);
    auto* velocity = reader.get();
    renderer->add_feature(std::move(reader));
    auto& weather = renderer->frame_override();
    weather.wind = true;
    weather.wind_velocity[2] = 9;
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 0, 2};
    const auto flag = world.create<jage::scene::Transform, rn::MeshRenderer, rn::Cloth>();
    world.get<rn::MeshRenderer>(flag)->mesh.id = 43;
    world.get<rn::MeshRenderer>(flag)->material.id = 44;
    world.get<rn::Cloth>(flag)->asset.id = 42;
    auto settings = rn::test_scene_settings();
    settings.width = 160;
    settings.height = 120;
    settings.environment_amortised = false;
    std::vector<std::uint8_t> image;
    jage::scene::TransformSystem transforms;
    (void)transforms.update(world);
    const auto before = jage::ecs::world_hash(world);
    for (int i = 0; i < 6; ++i) {
        settings.time_seconds = i / 30.0;
        JAGE_CHECK(renderer->render_to_image(world, settings, image, error));
    }
    const auto stats = renderer->skin_stats();
    JAGE_CHECK(stats.instances == 1 && stats.dispatches == 0 && stats.vertices == 160);
    JAGE_CHECK(velocity->saw_velocity);
    JAGE_CHECK(jage::ecs::world_hash(world) == before);
    float maximum = 0;
    for (const float v : velocity->pixels()) maximum = std::max(maximum, std::abs(v));
    std::printf("static mesh cloth motion %.4f px\n", static_cast<double>(maximum));
    JAGE_CHECK(maximum > 0.1f);
    asset.settings.capsules.push_back({0, {0.5f, -0.5f, -0.025f}, {0.5f, 0.5f, -0.025f}, 0.15f});
    renderer->bind_cloth(asset);
    JAGE_CHECK(renderer->render_to_image(world, settings, image, error));
    for (const auto& e : renderer->extracted()) if (e.entity == flag) {
        const auto* gpu = renderer->meshes().mesh(renderer->bound_mesh(e.mesh_key));
        JAGE_CHECK(gpu && gpu->bounds_max.z > 0.12f);
    }
    world.get<rn::Cloth>(flag)->enabled = false;
    JAGE_CHECK(renderer->render_to_image(world, settings, image, error));
    for (const auto& e : renderer->extracted()) if (e.entity == flag) JAGE_CHECK(!e.skinned);
}

JAGE_TEST(cloth, a_static_flag_writes_motion_without_a_skin_or_a_world_change) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("cloth-velocity");
    if (jage::test::require_graphics_device(dev != nullptr, "cloth motion")) flag_motion(std::move(dev));
}

JAGE_TEST(cloth, a_flag_stays_awake_for_a_near_texture_camera) {
    auto dev = jage::test::try_create_native_device("cloth-camera");
    if (!jage::test::require_graphics_device(dev, "cloth camera")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.region = grid(16, 10, false);
    asset.region.bounds_min = {-0.5f, -0.5f, 0};
    asset.region.bounds_max = {0.5f, 0.5f, 0};
    renderer.bind_mesh(43, renderer.meshes().add_primitive("cloth/near", asset.region));
    renderer.bind_cloth(asset);
    renderer.bind_material(44, renderer.materials().default_material());
    jage::ecs::World world;
    const auto flag = world.create<jage::scene::Transform, rn::MeshRenderer, rn::Cloth>();
    world.get<rn::MeshRenderer>(flag)->mesh.id = 43;
    world.get<rn::MeshRenderer>(flag)->material.id = 44;
    world.get<rn::Cloth>(flag)->asset.id = 42;
    const auto far_camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(far_camera)->position.z = 1000;
    const auto near_camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(near_camera)->position.z = 2;
    world.get<rn::Camera>(near_camera)->target_texture.id = renderer.create_render_texture("flag", 64, 64);
    world.advance_tick();
    std::vector<std::uint8_t> image;
    JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), image, error));
    JAGE_CHECK(renderer.stats().cameras == 2 && renderer.skin_stats().vertices == 160 && renderer.skin_stats().dispatches == 0);
}

JAGE_TEST(cloth, a_flag_lags_behind_its_moving_entity_across_a_change_of_the_render_origin) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("cloth-lag");
    if (!jage::test::require_graphics_device(dev != nullptr, "cloth lag")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*dev);
    std::string error;
    if (!renderer->init(error)) { JAGE_CHECK(false); return; }
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.region = grid(16, 10, false);
    asset.region.bounds_min = {-0.5f, -0.5f, 0};
    asset.region.bounds_max = {0.5f, 0.5f, 0};
    renderer->bind_mesh(43, renderer->meshes().add_primitive("cloth/lag", asset.region));
    renderer->bind_material(44, renderer->materials().default_material());
    renderer->bind_cloth(asset);
    renderer->frame_override().wind = true;
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, rn::Camera>();
    const auto flag = world.create<jage::scene::Transform, rn::MeshRenderer, rn::Cloth>();
    world.get<rn::MeshRenderer>(flag)->mesh.id = 43;
    world.get<rn::MeshRenderer>(flag)->material.id = 44;
    world.get<rn::Cloth>(flag)->asset.id = 42;
    auto settings = rn::test_scene_settings();
    settings.width = 80;
    settings.height = 60;
    settings.shadows = false;
    settings.environment_amortised = false;
    std::vector<std::uint8_t> image;
    float tip = 0, jump = 0;
    int origins = 0;
    auto origin = renderer->render_origin();
    for (int i = 0; i < 120; ++i) {
        const float z = rn::Renderer::kRenderOriginGrid - 7 + static_cast<float>(i) * (5.0f / 60);
        world.get<jage::scene::Transform>(flag)->position = {0, 0, z};
        world.get<jage::scene::Transform>(camera)->position = {0, 0, z + 2};
        settings.time_seconds = i / 60.0;
        if (!renderer->render_to_image(world, settings, image, error)) { JAGE_CHECK(false); return; }
        for (const auto& e : renderer->extracted()) if (e.entity == flag) {
            const auto* gpu = renderer->meshes().mesh(renderer->bound_mesh(e.mesh_key));
            if (!gpu) { JAGE_CHECK(false); return; }
            jump = std::max(jump, std::abs(gpu->bounds_min.z - tip));
            tip = gpu->bounds_min.z;
        }
        if (i > 0 && renderer->render_origin().z != origin.z) ++origins;
        origin = renderer->render_origin();
    }
    std::printf("flag at 5 m/s: tip %.3f m behind, at most %.4f m in a frame, %d origins\n", static_cast<double>(tip), static_cast<double>(jump), origins);
    JAGE_CHECK(tip < -0.3f && jump < 0.1f && origins == 1);
}

namespace {
float g_crate = 0.5f;
std::atomic<int> g_rays{0};
bool crate_ray(const jage::ecs::World&, Vec3 from, Vec3 to, Vec3& hit, Vec3& normal) {
    g_rays.fetch_add(1, std::memory_order_relaxed);
    if (from.y < g_crate || to.y > g_crate) return false;
    hit = {from.x, g_crate, from.z};
    normal = {0, 1, 0};
    return true;
}
}  // namespace

// Sheets lie on crates and sleep, each asks with one ray a frame whether its crate still stands, and all fall when it goes; no frame spends more than its rays.
JAGE_TEST(cloth, a_sheet_at_rest_falls_when_the_crate_under_it_goes) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("cloth-crate");
    if (!jage::test::require_graphics_device(dev != nullptr, "cloth on a crate")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*dev);
    std::string error;
    if (!renderer->init(error)) { JAGE_CHECK(false); return; }
    const auto kept = rn::cloth_ground();
    rn::register_cloth_ground(&crate_ray);
    g_crate = 0.5f;
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.region = grid(6, 6, false);
    for (auto& p : asset.region.positions) p = {p.x, 0, p.y};
    asset.region.bounds_min = {-0.5f, 0, -0.5f};
    asset.region.bounds_max = {0.5f, 0, 0.5f};
    asset.settings.pins.clear();
    asset.settings.max_distance = 20;
    asset.settings.gust = 0;
    renderer->bind_mesh(43, renderer->meshes().add_primitive("cloth/sheet", asset.region));
    renderer->bind_material(44, renderer->materials().default_material());
    renderer->bind_cloth(asset);
    renderer->frame_override().wind = true;
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 1, 4};
    constexpr int kSheets = 70;
    std::vector<jage::ecs::Entity> sheets;
    for (int i = 0; i < kSheets; ++i) {
        const auto sheet = sheets.emplace_back(world.create<jage::scene::Transform, rn::MeshRenderer, rn::Cloth>());
        world.get<jage::scene::Transform>(sheet)->position = {static_cast<float>(i % 10) * 0.3f - 1.5f, 0.7f, -static_cast<float>(i / 10) * 0.3f};
        world.get<rn::MeshRenderer>(sheet)->mesh.id = 43;
        world.get<rn::MeshRenderer>(sheet)->material.id = 44;
        world.get<rn::Cloth>(sheet)->asset.id = 42;
    }
    auto settings = rn::test_scene_settings();
    settings.width = 80;
    settings.height = 60;
    settings.shadows = false;
    settings.environment_amortised = false;
    std::vector<std::uint8_t> image;
    int frame = 0, most = 0;
    const auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            settings.time_seconds = ++frame / 60.0;
            g_rays = 0;
            if (!renderer->render_to_image(world, settings, image, error)) { JAGE_CHECK(false); return; }
            most = std::max(most, g_rays.load());
        }
    };
    // the lowest point of the sheet that lies lowest and of the one that lies highest
    const auto lowest = [&] {
        float low = 1e9f, high = -1e9f;
        for (const auto& e : renderer->extracted()) if (std::find(sheets.begin(), sheets.end(), e.entity) != sheets.end())
            if (const auto* gpu = renderer->meshes().mesh(renderer->bound_mesh(e.mesh_key))) { low = std::min(low, gpu->bounds_min.y + 0.7f); high = std::max(high, gpu->bounds_min.y + 0.7f); }
        return std::pair{low, high};
    };
    run(240);
    const auto on = lowest();
    const int asleep = g_rays;
    g_crate = 0;
    run(150);
    const auto off = lowest();
    rn::register_cloth_ground(kept);
    std::printf("    %d sheets on crates at %.3f to %.3f m with %d rays a frame asleep, %d at most; the crates gone, %.3f to %.3f m\n", kSheets, static_cast<double>(on.first), static_cast<double>(on.second), asleep, most, static_cast<double>(off.first), static_cast<double>(off.second));
    JAGE_CHECK(on.first > 0.49f && on.second < 0.6f && asleep == kSheets && most <= 512 && most > 400);
    JAGE_CHECK(off.first > -0.01f && off.second < 0.1f);
}

JAGE_TEST(floor, gl_previous_vertex_stream_carries_flag_motion) {
    using jage::rhi::DeviceClass;
    for (auto cls : {DeviceClass::Gl30, DeviceClass::Gl31})
        if (auto dev = jage::test::create_gles_device(cls, "cloth velocity")) flag_motion(std::move(dev));
}

JAGE_TEST(cloth, a_character_keeps_the_body_on_the_gpu_and_collides_the_second_part_against_the_rig) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("cloth-parts");
    if (!jage::test::require_graphics_device(dev != nullptr, "cloth parts")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*dev);
    std::string error;
    if (!renderer->init(error)) { JAGE_CHECK(false); return; }
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.settings.primitive = 1;
    asset.region = grid(13, 16, true);
    asset.region.bounds_min = {-0.5f, -0.5f, 0.17f};
    asset.region.bounds_max = {0.5f, 0.5f, 0.17f};
    asset.parents = {3, 0, 1, -1, 3};
    asset.settings.bone_radius = 0.44f;
    jage::assets::MeshBlob blob;
    blob.lods.resize(1);
    blob.lods[0].mesh = asset.region;
    const jage::assets::Mat4 bind[5] = {};
    auto body = asset.region;
    for (auto& v : body.positions) v.z -= 0.5f;
    body.bounds_min.z = body.bounds_max.z = -0.33f;
    const std::uint32_t meshes[] = {renderer->meshes().add_primitive("body", body), renderer->meshes().add_primitive("cape", asset.region)};
    renderer->bind_mesh_parts(43, meshes);
    JAGE_CHECK(renderer->bind_skin(rn::mesh_part_key(43, 1), blob, bind));
    blob.lods[0].mesh = body;
    JAGE_CHECK(renderer->bind_skin(43, blob, bind));
    renderer->bind_material(44, renderer->materials().default_material());
    renderer->set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<Mat4> bones) {
        if (bones.size() != 5) return false;
        bones[0] = Mat4::translation(0, -0.15f, 0);
        bones[1] = Mat4::translation(0, 0.15f, 0);
        bones[2] = Mat4::translation(0, -0.15f, 0.16f);
        bones[3] = Mat4::translation(0, -0.15f, -0.2f);
        bones[4] = Mat4::translation(0, 0.15f, -0.2f);
        return true;
    });
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 0, 2};
    const auto character = [&] {
        const auto entity = world.create<jage::scene::Transform, rn::MeshRenderer, rn::SkinnedMesh, rn::Cloth>();
        auto& mr = *world.get<rn::MeshRenderer>(entity);
        mr.mesh.id = 43;
        mr.material.id = 44;
        mr.materials.push_back({44});
        mr.materials.push_back({44});
        world.get<rn::Cloth>(entity)->asset.id = 42;
        return entity;
    };
    const auto entity = character();
    std::vector<std::string> warnings;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer" && d.message.starts_with("Cloth on entity "))
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    }, &warnings, nullptr);
    auto settings = rn::test_scene_settings();
    settings.width = 160;
    settings.height = 120;
    settings.environment_amortised = false;
    std::vector<std::uint8_t> with, without;
    renderer->bind_cloth(asset);
    JAGE_CHECK(renderer->render_to_image(world, settings, with, error));
    const auto stats = renderer->skin_stats();
    JAGE_CHECK(stats.instances == 2 && stats.dispatches == 1 && stats.vertices == 416);
    asset.settings.bone_radius = 0.25f;
    renderer->bind_cloth(asset);
    JAGE_CHECK(renderer->render_to_image(world, settings, without, error));
    const auto cape_height = [&] {
        for (const auto& e : renderer->extracted()) if (e.entity == entity && e.primitive == 1) {
            if (const auto* gpu = renderer->meshes().mesh(renderer->bound_mesh(e.mesh_key))) return gpu->bounds_max.z;
        }
        return -1.0f;
    };
    std::printf("two cape joints and unweighted child, peak offset %.6f m\n", static_cast<double>(cape_height() - 0.17f));
    JAGE_CHECK(std::abs(cape_height() - 0.17f) <= asset.settings.thickness);
    asset.settings.bone_radius = 0.44f;
    asset.settings.capsules.push_back({4, {0, -0.3f, 0}, {}, 0.04f});
    renderer->bind_cloth(asset);
    JAGE_CHECK(renderer->render_to_image(world, settings, without, error));
    JAGE_CHECK(std::abs(cape_height() - 0.17f) <= asset.settings.thickness);
    JAGE_CHECK(!with.empty() && with.size() == without.size() && with != without);
    const auto fallback = [&] {
        renderer->bind_cloth(asset);
        JAGE_CHECK(renderer->render_to_image(world, settings, without, error));
        JAGE_CHECK(renderer->skin_stats().dispatches == 2);
    };
    asset.settings.sleep_distance = 1;
    fallback();
    asset.settings.sleep_distance = 50;
    world.get<rn::Cloth>(entity)->enabled = false;
    fallback();
    JAGE_CHECK(warnings.empty());
    world.get<rn::Cloth>(entity)->enabled = true;
    asset.settings.pins = {1};
    fallback();
    JAGE_CHECK(warnings.size() == 1 && warnings[0] == "Cloth on entity " + std::to_string(entity.id()) + " failed to bind. Drawing the ordinary mesh");
    asset.settings.pins.clear();
    asset.settings.gust = 2;
    fallback();
    JAGE_CHECK(warnings.size() == 1);
    world.advance_tick();
    world.destroy(entity);
    const auto other = character();
    fallback();
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(warnings.size() == 2 && warnings[1] == "Cloth on entity " + std::to_string(other.id()) + " failed to update. Drawing the ordinary mesh");
}

JAGE_TEST(runtime, solved_capes_keep_four_influences_and_private_vertices_under_a_one_weight_limit) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("cloth-lod");
    if (!jage::test::require_graphics_device(dev != nullptr, "cloth LOD")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*dev);
    std::string error;
    if (!renderer->init(error)) { JAGE_CHECK(false); return; }
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.settings.bone_radius = 0;
    asset.region = grid(4, 4, true);
    asset.region.bounds_min = {-0.5f, -0.5f, 0.17f};
    asset.region.bounds_max = {0.5f, 0.5f, 0.17f};
    for (std::size_t i = 0; i < asset.region.weights.size(); ++i) {
        asset.region.joints[i] = static_cast<std::uint16_t>(i % 4);
        asset.region.weights[i] = 0.25f;
    }
    jage::assets::MeshBlob blob;
    blob.lods.resize(1);
    blob.lods[0].mesh = asset.region;
    const jage::assets::Mat4 bind[4] = {};
    renderer->bind_mesh(43, renderer->meshes().add_primitive("cloth/lod", asset.region));
    JAGE_CHECK(renderer->bind_skin(43, blob, bind));
    renderer->bind_material(44, renderer->materials().default_material());
    renderer->bind_cloth(asset);
    renderer->set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<Mat4> bones) {
        if (bones.size() != 4) return false;
        for (auto& bone : bones) bone = Mat4::translation(0, 0, 0);
        bones[3] = Mat4::translation(0, 0.4f, 0);
        return true;
    });
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 0, 2};
    const auto cape = [&] {
        const auto e = world.create<jage::scene::Transform, rn::MeshRenderer, rn::SkinnedMesh, rn::Cloth>();
        world.get<rn::MeshRenderer>(e)->mesh.id = 43;
        world.get<rn::MeshRenderer>(e)->material.id = 44;
        world.get<rn::Cloth>(e)->asset.id = 42;
        return e;
    };
    const auto a = cape(), b = cape();
    std::unordered_map<std::uint64_t, std::uint64_t> shares;
    std::unordered_map<std::uint64_t, std::uint32_t> limits{{a.id(), 1}, {b.id(), 1}};
    renderer->set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares, &limits}; });
    auto settings = rn::test_scene_settings();
    settings.width = 80;
    settings.height = 60;
    settings.shadows = false;
    settings.environment_amortised = false;
    const auto draw = [&] {
        world.advance_tick();
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer->render_to_image(world, settings, image, error));
        return renderer->skin_stats();
    };
    const auto key = [&](jage::ecs::Entity e) -> std::uint64_t {
        for (const auto& entry : renderer->extracted()) if (entry.entity == e) return entry.mesh_key;
        return 0;
    };
    draw();
    const auto first = key(a), second = key(b);
    JAGE_CHECK(first && second && first != second);
    shares[a.id()] = shares[b.id()] = 7;
    const auto solved = draw();
    JAGE_CHECK(solved.instances == 2 && solved.shared == 0 && solved.dispatches == 0);
    JAGE_CHECK(key(a) == first && key(b) == second);
    for (const auto id : {first, second}) {
        const auto* mesh = renderer->meshes().mesh(renderer->bound_mesh(id));
        // Only the fourth joint lifts the pinned edge, by 0.4 m at a quarter weight.
        JAGE_CHECK(mesh && std::abs(mesh->bounds_max.y - 0.6f) < 0.0001f);
    }
    asset.settings.sleep_distance = 1;
    renderer->bind_cloth(asset);
    const auto same = draw();
    JAGE_CHECK(same.instances == 1 && same.shared == 1 && same.dispatches == 1);
    limits[b.id()] = 2;
    const auto split = draw();
    JAGE_CHECK(split.instances == 2 && split.shared == 0 && split.dispatches == 2);
    renderer->set_presentation_source({});
}

JAGE_TEST(cloth, a_pinned_edge_follows_a_corrective_shape) {
    auto mesh = grid(4, 4, true);
    auto& fold = mesh.shapes.emplace_back();
    fold.name = "Fold";
    fold.deltas.push_back({0, {0, 0, 0.1f}, {}, {}});
    rn::ClothAsset c;
    rn::ClothSurface surface;
    JAGE_CHECK(surface.bind(mesh, c));
    const Mat4 bones[] = {Mat4::translation(0, 1, 0), Mat4::translation(0, 1, 0)};
    int frame = 0;
    for (const float weight : {0.0f, 0.5f, 1.0f, 0.0f}) {
        surface.shape({&weight, 1});
        JAGE_CHECK(surface.update(c, bones, {}, {}, {}, frame++ / 60.0, 1));
        const auto p = surface.mesh().positions[0];
        JAGE_CHECK(std::abs(p.y - 1.5f) < 0.0001f && std::abs(p.z - 0.17f - 0.1f * weight) < 0.0001f);
    }
}

namespace {
struct ShapedPair {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("shaped-pair");
    std::unique_ptr<rn::Renderer> renderer;
    rn::test::VelocityReader* velocity = nullptr;
    jage::ecs::World world;
    jage::ecs::Entity a, b;
    std::unordered_map<std::uint64_t, float> weights;
    rn::RenderSettings settings = rn::test_scene_settings();

    bool start(bool rigged, float initial = 0) {
        if (!jage::test::require_graphics_device(dev != nullptr, "shaped meshes")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { JAGE_CHECK(false); return false; }
        auto reader = std::make_unique<rn::test::VelocityReader>(*dev);
        velocity = reader.get();
        renderer->add_feature(std::move(reader));
        jage::assets::MeshBlob blob;
        auto& mesh = blob.lods.emplace_back().mesh;
        mesh = grid(4, 4, rigged);
        mesh.bounds_min = {-0.5f, -0.5f, 0};
        mesh.bounds_max = {0.5f, 0.5f, 0.17f};
        auto& side = mesh.shapes.emplace_back();
        side.name = "Side";
        side.initial = initial;
        for (std::uint32_t i = 0; i < mesh.positions.size(); ++i) side.deltas.push_back({i, {0.1f, 0, 0}, {}, {}});
        const jage::assets::Mat4 bind[2] = {};
        renderer->bind_mesh(43, renderer->meshes().add_primitive("shaped/pair", mesh));
        JAGE_CHECK(renderer->bind_skin(43, blob, rigged ? std::span<const jage::assets::Mat4>(bind) : std::span<const jage::assets::Mat4>()));
        renderer->bind_material(44, renderer->materials().default_material());
        renderer->set_pose_source([](const auto&, auto, auto, std::span<Mat4> bones) { std::ranges::fill(bones, Mat4{}); return true; });
        renderer->set_shape_source([this](const auto&, auto e, auto, std::span<float> out) { if (const auto it = weights.find(e.id()); it != weights.end()) out[0] = it->second; });
        const auto camera = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(camera)->position = {0, 0, 3};
        for (auto* e : {&a, &b}) {
            *e = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<jage::scene::Transform>(*e)->position.x = e == &a ? -0.6f : 0.6f;
            world.get<rn::MeshRenderer>(*e)->mesh.id = 43;
            world.get<rn::MeshRenderer>(*e)->material.id = 44;
            if (rigged) JAGE_CHECK(world.add(*e, jage::ecs::type_id<rn::SkinnedMesh>()));
        }
        settings.width = 160;
        settings.height = 120;
        settings.environment_amortised = false;
        return true;
    }
    rn::Renderer::SkinStats draw() {
        std::vector<std::uint8_t> image;
        std::string error;
        JAGE_CHECK(renderer->render_to_image(world, settings, image, error));
        return renderer->skin_stats();
    }
    float motion() const {
        float most = 0;
        for (const float v : velocity->pixels()) most = std::max(most, std::abs(v));
        return most;
    }
};
}  // namespace

JAGE_TEST(runtime, crowd_members_share_vertices_until_their_own_shape_is_on) {
    const jage::test::QuietDevices quiet;
    ShapedPair pair;
    if (!pair.start(true)) return;
    const std::unordered_map<std::uint64_t, std::uint64_t> shares{{pair.a.id(), 7}, {pair.b.id(), 7}};
    pair.renderer->set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares}; });
    const auto rest = pair.draw();
    JAGE_CHECK(rest.instances == 1 && rest.shared == 1 && rest.dispatches == 1);
    pair.weights[pair.b.id()] = 1;
    const auto shaped = pair.draw();
    JAGE_CHECK(shaped.instances == 2 && shaped.shared == 0 && shaped.dispatches == 2);
    pair.weights.clear();
    const auto back = pair.draw();
    JAGE_CHECK(back.instances == 1 && back.shared == 1);
}

JAGE_TEST(runtime, crowd_members_with_a_default_shape_share_vertices) {
    const jage::test::QuietDevices quiet;
    ShapedPair pair;
    if (!pair.start(true, 0.5f)) return;
    const std::unordered_map<std::uint64_t, std::uint64_t> shares{{pair.a.id(), 7}, {pair.b.id(), 7}};
    pair.renderer->set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares}; });
    const auto rest = pair.draw();
    JAGE_CHECK(rest.instances == 1 && rest.shared == 1 && rest.dispatches == 1);
    pair.weights[pair.b.id()] = 0;
    const auto shaped = pair.draw();
    JAGE_CHECK(shaped.instances == 2 && shaped.shared == 0);
}

JAGE_TEST(runtime, a_static_mesh_writes_the_motion_of_its_shape_from_the_first_frame_and_back_to_rest) {
    const jage::test::QuietDevices quiet;
    ShapedPair pair;
    if (!pair.start(false)) return;
    for (int i = 0; i < 3; ++i) JAGE_CHECK(pair.draw().dispatches == 0);
    JAGE_CHECK(pair.motion() < 0.01f);
    pair.weights[pair.a.id()] = 1;
    JAGE_CHECK(pair.draw().dispatches == 1);
    const float out = pair.motion();
    JAGE_CHECK(pair.draw().dispatches == 1 && pair.motion() < 0.01f);
    pair.weights.clear();
    JAGE_CHECK(pair.draw().dispatches == 1);
    const float back = pair.motion();
    std::printf("    shape motion %.3f px out, %.3f px back\n", static_cast<double>(out), static_cast<double>(back));
    JAGE_CHECK(out > 1 && std::abs(out - back) < 0.05f);
    JAGE_CHECK(pair.draw().dispatches == 0 && pair.motion() < 0.01f);
}

// The game renders a camera of its own four times between two frames, and that camera's layers leave both parts out.
JAGE_TEST(cloth, four_script_draws_that_miss_a_mesh_keep_its_vertices_and_its_motion) {
    const jage::test::QuietDevices quiet;
    for (const bool rigged : {true, false}) {
        ShapedPair pair;
        if (!pair.start(rigged)) return;
        const auto icon = pair.world.create<jage::scene::Transform, rn::Camera>();
        pair.world.get<jage::scene::Transform>(icon)->position.z = 3;
        pair.world.get<rn::Camera>(icon)->layers = 2;
        pair.world.get<rn::Camera>(icon)->target_texture.id = pair.renderer->create_render_texture("shaped/icon", 32, 32);
        pair.world.advance_tick();
        pair.settings.shadows = false;
        const std::uint32_t parts = rigged ? 2 : 1;
        for (int i = 0; i < 3; ++i) (void)pair.draw();
        const jage::test::RhiErrors errors;
        float out[2]{}, back[2]{};
        for (const bool scripted : {false, true}) {
            const auto next = [&](float weight) {
                pair.weights[pair.a.id()] = weight;
                std::uint32_t drawn = 0;
                for (int i = 0; scripted && i < 4; ++i) {
                    pair.world.advance_tick();
                    pair.dev->begin_frame();
                    JAGE_CHECK(pair.renderer->render_camera(pair.world, icon, pair.settings));
                    pair.dev->end_frame();
                    drawn += pair.renderer->skin_stats().dispatches;
                }
                const auto stats = pair.draw();
                JAGE_CHECK(drawn == 0 && stats.dispatches == parts && (!rigged || stats.moving == 2));
                return pair.motion();
            };
            out[scripted] = next(1);
            back[scripted] = next(0);
            for (int i = 0; i < 2; ++i) (void)pair.draw();
        }
        std::printf("    %s: motion %.3f px out and %.3f back, with four draws between %.3f and %.3f\n%s", rigged ? "skinned" : "shaped",
                    static_cast<double>(out[0]), static_cast<double>(back[0]), static_cast<double>(out[1]), static_cast<double>(back[1]), errors.text().c_str());
        JAGE_CHECK(errors.text().empty() && out[0] > 1 && back[0] > 1);
        JAGE_CHECK(std::abs(out[1] - out[0]) < 0.05f && std::abs(back[1] - back[0]) < 0.05f);
    }
}

JAGE_TEST(cloth, the_headless_probe_reports_the_simulated_vertices) {
    for (const auto& probe : jage::core::probes()) if (probe.subsystem == "renderer" && probe.name == "cloth") {
        const auto report = jage::core::run_probe(probe);
        JAGE_CHECK(report.ok && !report.metrics.empty() && report.metrics.front().value == 4);
        return;
    }
    JAGE_CHECK(false);
}

JAGE_TEST(cloth, a_tube_stays_closed_at_a_split_uv_under_wind) {
    auto m = grid(9, 6, true);
    for (unsigned i = 0; i < m.positions.size(); ++i) {
        const float angle = static_cast<float>(i % 9 % 8) * 0.78539816f;
        m.positions[i].x = 0.2f * std::cos(angle);
        m.positions[i].z = 0.2f * std::sin(angle);
        if (i % 9 == 8) {
            m.weights[4 * i] = 1;
            m.weights[4 * i + 1] = 0;
        }
    }
    rn::ClothSurface surface;
    rn::ClothAsset c;
    JAGE_CHECK(surface.bind(m, c));
    float gap = 0, normal = 0;
    for (int i = 0; i < 90; ++i) {
        JAGE_CHECK(surface.update(c, {}, {}, {4, 0, 3}, {0, -9.81f, 0}, i / 60.0, 2));
        const auto& mesh = surface.mesh();
        for (unsigned a = 9; a < 54; a += 9) {
            const auto v = mesh.positions[a], w = mesh.positions[a + 8], n = mesh.normals[a], t = mesh.normals[a + 8];
            gap = std::max(gap, std::hypot(v.x - w.x, v.y - w.y, v.z - w.z));
            normal = std::max(normal, std::hypot(n.x - t.x, n.y - t.y, n.z - t.z));
        }
    }
    std::printf("tube seam %.7f m, normal delta %.7f\n", static_cast<double>(gap), static_cast<double>(normal));
    JAGE_CHECK(gap == 0 && normal == 0 && surface.mesh().uv0[8].x == 1);
    m.weights[0] = 0;
    m.weights[1] = 1;
    const Mat4 poses[] = {Mat4::identity(), Mat4::translation(0, 0, 1)};
    JAGE_CHECK(surface.bind(m, c) && surface.update(c, poses, {}, {}, {}, 0, 1));
    JAGE_CHECK(surface.mesh().positions[0].z - surface.mesh().positions[8].z > 0.99f);
}

JAGE_TEST(cloth, pressure_depends_on_incidence_and_not_the_clock_origin) {
    rn::ClothAsset c;
    c.gust = 0;
    const auto load = [&](Vec3 wind, double origin) {
        rn::ClothSurface surface;
        JAGE_CHECK(surface.bind(grid(9, 6, false), c));
        for (int i = 0; i < 12; ++i) JAGE_CHECK(surface.update(c, {}, {}, wind, {}, origin + i / 60.0, 2));
        return surface.mesh().positions.back().z;
    };
    const float edge = load({5, 0, 0}, 0), face = load({0, 0, 5}, 0);
    std::printf("edge-on %.6f m, broadside %.6f m\n", static_cast<double>(edge), static_cast<double>(face));
    JAGE_CHECK(std::abs(edge) < 0.001f && face > 0.02f);
    JAGE_CHECK(std::abs(load({5, 0, 1}, 0) - load({5, 0, 1}, 0.25)) < 0.0001f);
}

JAGE_TEST(cloth, a_brief_gap_preserves_the_drape) {
    rn::ClothSurface surface;
    rn::ClothAsset c;
    JAGE_CHECK(surface.bind(grid(8, 8, false), c));
    for (int i = 0; i < 30; ++i) JAGE_CHECK(surface.update(c, {}, {}, {0, 0, 6}, {}, i / 60.0, 2));
    const auto tip = surface.mesh().positions.back();
    JAGE_CHECK(tip.z > 0.1f && surface.update(c, {}, {}, {0, 0, 6}, {}, 0.85, 2));
    JAGE_CHECK(surface.mesh().positions.back().z > 0.5f * tip.z);
}

// A sheet of 1 m falls on a slope that ends in a step: it lies on both levels and hangs over the edge between them.
static void falling_sheet(float unit) {
    constexpr int n = 21;
    jage::assets::MeshPrimitive m;
    jage::renderer::ClothAsset c;
    for (int z = 0; z < n; ++z) for (int x = 0; x < n; ++x) m.positions.push_back({(static_cast<float>(x) / (n - 1) - 0.5f) * unit, 0.6f * unit, (static_cast<float>(z) / (n - 1) - 0.5f) * unit});
    for (std::uint32_t z = 0; z + 1 < n; ++z) for (std::uint32_t x = 0; x + 1 < n; ++x) {
        const std::uint32_t a = z * n + x, b = a + 1, d = a + n, e = d + 1;
        m.indices.insert(m.indices.end(), {a, d, b, b, d, e});
    }
    c.max_distance = std::min(20 * unit, 100.0f);  // the most an asset may say, 1 m of a mesh in centimetres
    c.thickness = 0.01f * unit;
    const auto height = [](float x, float z) { return 0.1f * z + (x < 0.15f ? 0.3f : 0.0f); };
    const Vec3 up{0, 1 / std::sqrt(1.01f), -0.1f / std::sqrt(1.01f)};
    std::vector<jage::renderer::ClothGround> ground;
    for (const float z : {-0.33f, 0.0f, 0.33f}) for (const float x : {-0.33f, 0.0f, 0.33f}) ground.push_back({{x * unit, height(x, z) * unit, z * unit}, up});
    float lowest[2] = {}, still = 0, edge = 0;
    for (const bool on : {true, false}) {
        jage::renderer::ClothSurface surface;
        JAGE_CHECK(surface.bind(m, c));
        for (int i = 0; i < 240; ++i) {
            const auto before = surface.mesh().positions;
            JAGE_CHECK(surface.update(c, {}, {}, {}, {0, -9.81f * unit, 0}, i / 60.0, 3, 8, {}, on ? std::span<const jage::renderer::ClothGround>(ground) : std::span<const jage::renderer::ClothGround>{}, 1 / unit));
            if (on && i >= 210) for (std::size_t k = 0; k < before.size(); ++k) {
                float& most = std::abs(before[k].x / unit - 0.165f) > 0.1f ? still : edge;
                most = std::max(most, std::abs(surface.mesh().positions[k].y - before[k].y) / unit);
            }
        }
        float& low = lowest[on ? 0 : 1];
        low = 1e9f;
        for (const auto& p : surface.mesh().positions) if (std::abs(p.x / unit - 0.165f) > 0.03f) low = std::min(low, p.y / unit - height(p.x / unit, p.z / unit));
        auto box = surface.box();
        for (Vec3* v : {&box.first, &box.second}) *v = {v->x / unit, v->y / unit, v->z / unit};
        if (on) std::printf("    %.0f units a metre: the sheet spans x %.2f to %.2f and lies %.3f to %.3f m high\n", static_cast<double>(unit), static_cast<double>(box.first.x), static_cast<double>(box.second.x), static_cast<double>(box.first.y), static_cast<double>(box.second.y));
        if (on) JAGE_CHECK(box.first.y < 0.05f && box.second.y > 0.3f);
    }
    std::printf("    lowest vertex %.4f m above the ground, %.2f m without it, at most %.5f m of motion in a frame, %.5f m at the edge\n", static_cast<double>(lowest[0]), static_cast<double>(lowest[1]), static_cast<double>(still), static_cast<double>(edge));
    JAGE_CHECK(lowest[0] > 0.005f && lowest[1] < (unit > 1 ? -0.3f : -5.0f) && still < 0.001f && edge < 0.01f);
}

JAGE_TEST(cloth, a_falling_sheet_lies_on_the_ground_and_over_an_edge) { for (const float unit : {1.0f, 100.0f}) falling_sheet(unit); }

// A body comes down on a sheet on the ground, its capsules 3 cm into it, lies there and is dragged a hand's breadth: the sheet stays spread under it.
JAGE_TEST(cloth, a_sheet_under_a_lying_body_keeps_its_size) {
    constexpr int n = 21;
    jage::assets::MeshPrimitive m;
    jage::renderer::ClothAsset c;
    for (int z = 0; z < n; ++z) for (int x = 0; x < n; ++x) m.positions.push_back({static_cast<float>(x) / (n - 1) - 0.5f, 0.02f, static_cast<float>(z) / (n - 1) - 0.5f});
    for (std::uint32_t z = 0; z + 1 < n; ++z) for (std::uint32_t x = 0; x + 1 < n; ++x) {
        const std::uint32_t a = z * n + x, b = a + 1, d = a + n, e = d + 1;
        m.indices.insert(m.indices.end(), {a, d, b, b, d, e});
    }
    c.max_distance = 20;
    c.thickness = 0.01f;
    const jage::renderer::ClothGround floor{{0, 0, 0}, {0, 1, 0}};
    constexpr float kRadius = 0.13f;
    jage::renderer::ClothSurface surface;
    JAGE_CHECK(surface.bind(m, c));
    float still = 0;
    for (int i = 0; i < 240; ++i) {
        const float t = static_cast<float>(i) / 60, high = std::max(kRadius - 0.03f, 0.6f - 2 * t), aside = std::clamp(t - 1.5f, 0.0f, 0.5f) * 0.2f;
        const jage::renderer::ClothCapsule body[] = {{{aside - 0.08f, high, -0.4f}, {aside - 0.08f, high, 0.4f}, kRadius}, {{aside + 0.08f, high, -0.4f}, {aside + 0.08f, high, 0.4f}, kRadius}};
        const auto before = surface.mesh().positions;
        JAGE_CHECK(surface.update(c, {}, body, {}, {0, -9.81f, 0}, i / 60.0, 3, 8, {}, {&floor, 1}));
        if (i >= 210) for (std::size_t k = 0; k < before.size(); ++k) still = std::max(still, std::hypot(surface.mesh().positions[k].x - before[k].x, surface.mesh().positions[k].z - before[k].z));
    }
    const auto& p = surface.mesh().positions;
    float area = 0;
    for (std::size_t k = 0; k + 2 < m.indices.size(); k += 3) {
        const auto &a = p[m.indices[k]], &b = p[m.indices[k + 1]], &d = p[m.indices[k + 2]];
        area += 0.5f * std::abs((b.x - a.x) * (d.z - a.z) - (d.x - a.x) * (b.z - a.z));
    }
    const auto box = surface.box();
    std::printf("    the sheet covers %.3f of 1 square metre, x %.3f to %.3f, %.3f to %.3f m high, at most %.5f m of motion in a frame\n", static_cast<double>(area), static_cast<double>(box.first.x), static_cast<double>(box.second.x),
                static_cast<double>(box.first.y), static_cast<double>(box.second.y), static_cast<double>(still));
    JAGE_CHECK(area > 0.93f && box.first.x < -0.35f && box.first.y > 0 && still < 0.001f);
}

JAGE_TEST(cloth, a_vertex_clears_two_overlapping_capsules_even_on_the_line_of_centres) {
    rn::ClothSurface surface;
    rn::ClothAsset c;
    JAGE_CHECK(surface.bind(grid(3, 3, false), c));
    const rn::ClothCapsule pair[] = {{{-0.09f, -1, 0}, {-0.09f, 1, 0}, 0.1f}, {{0.09f, -1, 0}, {0.09f, 1, 0}, 0.1f}};
    JAGE_CHECK(surface.update(c, {}, pair, {}, {}, 0, 2));
    const auto v = surface.mesh().positions[4];
    for (auto cap : pair) JAGE_CHECK(std::hypot(v.x - cap.a.x, v.z) >= cap.radius + c.thickness - 0.00001f);
}

// A running man's 46 capsules under a cape: none is missed by a vertex that comes to it within a frame, and what they cost is printed beside none and one.
JAGE_TEST(cloth, a_cape_on_a_whole_running_body_stays_outside_every_capsule) {
    const auto body = [](float time) {
        std::vector<rn::ClothCapsule> caps;
        const auto limb = [&](Vec3 a, Vec3 b, float radius) { caps.push_back({a, b, radius}); };
        for (int i = 0; i < 7; ++i) for (const float x : {-0.09f, 0.0f, 0.09f}) limb({x, -0.45f + 0.13f * static_cast<float>(i), -0.03f}, {x, -0.4f + 0.13f * static_cast<float>(i), 0.03f}, 0.09f);
        limb({0, 0.45f, 0}, {0, 0.6f, 0}, 0.08f);
        for (const float side : {-1.0f, 1.0f}) {
            const float swing = 0.9f * side * std::sin(9 * time);
            const auto at = [&](float x, float y, float down, float bend) {
                const float a = swing + bend;
                return Vec3{side * x, y - down * std::cos(a), -down * std::sin(a)};
            };
            limb({side * 0.08f, 0.38f, 0}, {side * 0.2f, 0.36f, 0}, 0.07f);
            limb(at(0.24f, 0.34f, 0, 0), at(0.26f, 0.34f, 0.28f, 0), 0.055f);
            limb(at(0.26f, 0.34f, 0.28f, 0), at(0.27f, 0.34f, 0.5f, -0.5f), 0.045f);
            limb(at(0.1f, -0.45f, 0, 0), at(0.1f, -0.45f, 0.42f, 0), 0.09f);
            limb(at(0.1f, -0.45f, 0.42f, 0), at(0.1f, -0.45f, 0.8f, 0.4f), 0.06f);
            for (int k = 0; k < 7; ++k) limb(at(0.27f, 0.34f, 0.5f + 0.02f * static_cast<float>(k), -0.5f), at(0.28f, 0.34f, 0.53f + 0.02f * static_cast<float>(k), -0.5f), 0.02f);
        }
        return caps;
    };
    auto cape = grid(29, 33, false);
    for (std::size_t i = 0; i < cape.positions.size(); ++i) {
        auto& v = cape.positions[i];
        cape.colors[i].x = i < 29 ? 1.0f : 0.0f;
        v = {v.x * 0.55f, 0.42f + 1.1f * (v.y - 0.5f), -0.16f};
    }
    rn::ClothAsset c;
    c.thickness = 0.02f;
    using Clock = std::chrono::steady_clock;
    const auto run = [&](std::size_t keep, float& deepest) {
        rn::ClothSurface surface;
        std::vector<double> took;
        JAGE_CHECK(surface.bind(cape, c));
        for (int i = 0; i < 240; ++i) {
            auto caps = body(static_cast<float>(i) / 60);
            caps.resize(std::min(keep, caps.size()));
            const auto start = Clock::now();
            const bool drawn = surface.update(c, {}, caps, {}, {0, -9.81f, 0}, i / 60.0, 2, 4, Mat4::translation(0, 0, 5.0f / 60));
            took.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
            JAGE_CHECK(drawn);
            for (std::size_t k = 29; k < cape.positions.size(); ++k) for (const auto& cap : caps) {
                const auto p = surface.mesh().positions[k];
                const Vec3 axis{cap.b.x - cap.a.x, cap.b.y - cap.a.y, cap.b.z - cap.a.z}, d{p.x - cap.a.x, p.y - cap.a.y, p.z - cap.a.z};
                const float t = std::clamp((d.x * axis.x + d.y * axis.y + d.z * axis.z) / (axis.x * axis.x + axis.y * axis.y + axis.z * axis.z), 0.0f, 1.0f);
                deepest = std::max(deepest, cap.radius + c.thickness - std::hypot(d.x - axis.x * t, d.y - axis.y * t, d.z - axis.z * t));
            }
        }
        double sum = 0;
        for (const auto& v : surface.mesh().positions) sum += static_cast<double>(v.x) + 3 * static_cast<double>(v.y) + 7 * static_cast<double>(v.z);
        std::ranges::sort(took);
        std::printf("    %zu capsules: median %.1f us a frame, p90 %.1f, a vertex at most %.5f m inside one, checksum %.17g\n", std::min(keep, body(0).size()), took[120], took[216], static_cast<double>(deepest), sum);
    };
    float none = 0, one = 0, all = 0;
    run(0, none);
    run(1, one);
    run(64, all);
    JAGE_CHECK(body(0).size() == 46 && all < 0.001f);
}

JAGE_TEST(cloth, a_thousand_mobile_vertices_with_skinned_contacts_and_upload) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("cloth-cost");
    if (!jage::test::require_graphics_device(dev != nullptr, "cloth cost")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto renderer = std::make_unique<rn::Renderer>(*dev);
    std::string error;
    if (!renderer->init(error)) { JAGE_CHECK(false); return; }
    rn::PreparedCloth asset;
    asset.id = 42;
    asset.mesh = 43;
    asset.region = grid(25, 41, true);
    asset.region.bounds_min = {-0.5f, -0.5f, 0.17f};
    asset.region.bounds_max = {0.5f, 0.5f, 0.17f};
    asset.settings.bone_radius = 0;
    asset.settings.capsules = {{0, {0, -0.07f, 0}, {0, 0.29f, 0}, 0.15f},
                               {0, {0, 0.42f, 0}, {0, 0.58f, 0}, 0.1f}};
    for (const float side : {-1.0f, 1.0f}) {
        auto& caps = asset.settings.capsules;
        caps.push_back({1, {0.09f * side, 0, 0}, {0.11f * side, -0.37f, 0}, 0.1f});
        caps.push_back({1, {0.11f * side, -0.37f, 0}, {0.1f * side, -0.75f, 0}, 0.07f});
        caps.push_back({0, {0.15f * side, 0.32f, 0}, {0.28f * side, 0.1f, 0}, 0.07f});
        caps.push_back({1, {0.28f * side, 0.1f, 0}, {0.32f * side, -0.15f, 0}, 0.06f});
    }
    jage::assets::MeshBlob blob;
    blob.lods.resize(1);
    blob.lods[0].mesh = asset.region;
    const jage::assets::Mat4 bind[2] = {};
    renderer->bind_mesh(43, renderer->meshes().add_primitive("cloth/cost", asset.region));
    JAGE_CHECK(renderer->bind_skin(43, blob, bind));
    renderer->bind_material(44, renderer->materials().default_material());
    renderer->bind_cloth(asset);
    int frame = 0;
    renderer->set_pose_source([&frame](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<Mat4> bones) {
        bones[0] = Mat4::translation(0.03f * stride(frame), 0, 0);
        bones[1] = Mat4::translation(-0.03f * stride(frame), 0, 0);
        return true;
    });
    auto& weather = renderer->frame_override();
    weather.wind = true;
    weather.wind_velocity[2] = -6;
    jage::ecs::World world;
    const auto camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 0, 2};
    const auto cape = world.create<jage::scene::Transform, rn::MeshRenderer, rn::SkinnedMesh, rn::Cloth>();
    world.get<rn::MeshRenderer>(cape)->mesh.id = 43;
    world.get<rn::MeshRenderer>(cape)->material.id = 44;
    world.get<rn::Cloth>(cape)->asset.id = 42;
    auto settings = rn::test_scene_settings();
    settings.width = 80;
    settings.height = 60;
    settings.shadows = false;
    settings.environment_amortised = false;
    std::vector<std::uint8_t> image;
    std::vector<std::int64_t> samples;
    double sum = 0;
    for (; frame < 80; ++frame) {
        settings.time_seconds = frame / 60.0;
        if (!renderer->render_to_image(world, settings, image, error)) { JAGE_CHECK(false); return; }
        const auto stats = renderer->skin_stats();
        JAGE_CHECK(stats.instances == 1 && stats.dispatches == 0 && stats.vertices == 1025);
        if (frame < 20) continue;
        samples.push_back(stats.cpu_ns);
        sum += static_cast<double>(stats.cpu_ns);
    }
    std::sort(samples.begin(), samples.end());
    std::printf("1000 free + 25 fixed, 10 capsules and upload, 60 frames mean %.3f us, median %.3f us, p95 %.3f us\n",
                sum / 60000, static_cast<double>(samples[30]) / 1000, static_cast<double>(samples[56]) / 1000);
}
