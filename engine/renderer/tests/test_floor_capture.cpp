// renderer.floor, skinning by vertex capture (manual 15 "Skinned meshes"): vsSkin captured on the GL classes
// against csSkin on the native device, both against the CPU's linear blend skinning.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;

namespace {

double dbl(float f) { return static_cast<double>(f); }

// a fixed stream: the same inputs on every machine and compiler
struct Lcg {
    std::uint64_t s;
    float next(float lo, float hi) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return lo + (hi - lo) * static_cast<float>((s >> 40) & 0xFFFFFFu) / 16777216.0f;
    }
    std::uint32_t word() { s = s * 6364136223846793005ull + 1442695040888963407ull; return static_cast<std::uint32_t>(s >> 32); }
};

rn::SkinProbe make_probe(std::uint32_t vertices, std::uint32_t joints) {
    Lcg g{20261204};
    rn::SkinProbe p;
    for (std::uint32_t j = 0; j < joints; ++j) {
        // a rotation from a unit quaternion, a scale near one and a translation: three rows of an affine matrix
        float q[4] = {g.next(-1, 1), g.next(-1, 1), g.next(-1, 1), g.next(-1, 1)};
        const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        for (float& c : q) c /= l;
        const float x = q[0], y = q[1], z = q[2], w = q[3], k = g.next(0.8f, 1.25f);
        const float m[12] = {k * (1 - 2 * (y * y + z * z)), k * 2 * (x * y - z * w), k * 2 * (x * z + y * w), g.next(-3, 3),
                             k * 2 * (x * y + z * w), k * (1 - 2 * (x * x + z * z)), k * 2 * (y * z - x * w), g.next(-3, 3),
                             k * 2 * (x * z - y * w), k * 2 * (y * z + x * w), k * (1 - 2 * (x * x + y * y)), g.next(-3, 3)};
        p.palette.insert(p.palette.end(), m, m + 12);
    }
    for (std::uint32_t v = 0; v < vertices; ++v) {
        rn::GpuVertex gv{};
        gv.px = g.next(-2, 2); gv.py = g.next(-2, 2); gv.pz = g.next(-2, 2);
        const float nx = g.next(-1, 1), ny = g.next(-1, 1), nz = g.next(-1, 1), nl = std::sqrt(nx * nx + ny * ny + nz * nz) + 1e-3f;
        gv.nx = nx / nl; gv.ny = ny / nl; gv.nz = nz / nl;
        gv.tx = -gv.ny; gv.ty = gv.nx; gv.tz = 0; gv.tw = (v & 1u) != 0 ? 1.0f : -1.0f;
        gv.u0 = g.next(0, 1); gv.v0 = g.next(0, 1); gv.u1 = g.next(0, 1); gv.v1 = g.next(0, 1);
        gv.color = g.word();
        gv.anim_blend = g.next(0, 1);
        p.source.push_back(gv);
        std::uint32_t joint[8];
        for (std::uint32_t& j : joint) j = g.word() % joints;
        for (std::uint32_t k = 0; k < 4; ++k) p.weights.push_back(joint[2 * k] | (joint[2 * k + 1] << 16));
        // every fourth vertex has no weight (the identity), others one to four influences, some zero
        const std::uint32_t used = (v % 4u == 3u) ? 0u : 1u + v % 4u;
        for (std::uint32_t k = 0; k < 8; ++k) {
            const float wgt = k < used ? g.next(0.05f, 1.0f) : 0.0f;
            std::uint32_t bits;
            std::memcpy(&bits, &wgt, 4);
            p.weights.push_back(bits);
        }
    }
    p.influences = 4;
    return p;
}

// skinning.slang's arithmetic in double
std::vector<double> cpu_skin(const rn::SkinProbe& p) {
    std::vector<double> out;
    for (std::size_t v = 0; v < p.source.size(); ++v) {
        double m[12] = {}, total = 0;
        for (std::uint32_t k = 0; k < p.influences; ++k) {
            float wgt;
            std::memcpy(&wgt, &p.weights[v * 12 + 4 + k], 4);
            if (wgt <= 0) continue;
            const std::uint32_t pair = p.weights[v * 12 + k / 2], joint = (k & 1u) != 0 ? pair >> 16 : pair & 0xFFFFu;
            for (int i = 0; i < 12; ++i) m[i] += static_cast<double>(p.palette[joint * 12 + static_cast<std::size_t>(i)]) * dbl(wgt);
            total += dbl(wgt);
        }
        if (total <= 0) { std::fill(std::begin(m), std::end(m), 0.0); m[0] = m[5] = m[10] = 1; }
        else for (double& c : m) c /= total;
        const rn::GpuVertex& s = p.source[v];
        const double pos[3] = {dbl(s.px), dbl(s.py), dbl(s.pz)}, n[3] = {dbl(s.nx), dbl(s.ny), dbl(s.nz)}, t[3] = {dbl(s.tx), dbl(s.ty), dbl(s.tz)};
        double sp[3], sn[3], st[3];
        for (int r3 = 0; r3 < 3; ++r3) {
            sp[r3] = m[r3 * 4] * pos[0] + m[r3 * 4 + 1] * pos[1] + m[r3 * 4 + 2] * pos[2] + m[r3 * 4 + 3];
            sn[r3] = m[r3 * 4] * n[0] + m[r3 * 4 + 1] * n[1] + m[r3 * 4 + 2] * n[2];
            st[r3] = m[r3 * 4] * t[0] + m[r3 * 4 + 1] * t[1] + m[r3 * 4 + 2] * t[2];
        }
        const double ln = std::sqrt(sn[0] * sn[0] + sn[1] * sn[1] + sn[2] * sn[2]), lt = std::sqrt(st[0] * st[0] + st[1] * st[1] + st[2] * st[2]);
        for (int i = 0; i < 3; ++i) { sn[i] = ln > 1e-12 ? sn[i] / ln : n[i]; st[i] = lt > 1e-12 ? st[i] / lt : t[i]; }
        out.insert(out.end(), {sp[0], sp[1], sp[2], sn[0], sn[1], sn[2], st[0], st[1], st[2]});
    }
    return out;
}

// the largest deviation of positions, normals and tangents relative to max(1, |reference|); words 9 to 15 must be equal
double deviation(const std::vector<rn::GpuVertex>& got, const std::vector<double>& ref, const rn::SkinProbe& p, bool& words_equal) {
    double worst = 0;
    words_equal = got.size() == p.source.size();
    for (std::size_t v = 0; v < got.size() && words_equal; ++v) {
        const float f[9] = {got[v].px, got[v].py, got[v].pz, got[v].nx, got[v].ny, got[v].nz, got[v].tx, got[v].ty, got[v].tz};
        for (int i = 0; i < 9; ++i) worst = std::max(worst, std::fabs(dbl(f[i]) - ref[v * 9 + static_cast<std::size_t>(i)]) / std::max(1.0, std::fabs(ref[v * 9 + static_cast<std::size_t>(i)])));
        words_equal = std::memcmp(&got[v].tw, &p.source[v].tw, sizeof(rn::GpuVertex) - offsetof(rn::GpuVertex, tw)) == 0;
    }
    return worst;
}

std::vector<double> as_reference(const std::vector<rn::GpuVertex>& a) {
    std::vector<double> out;
    for (const rn::GpuVertex& v : a) out.insert(out.end(), {dbl(v.px), dbl(v.py), dbl(v.pz), dbl(v.nx), dbl(v.ny), dbl(v.nz), dbl(v.tx), dbl(v.ty), dbl(v.tz)});
    return out;
}

}  // namespace

// The captured skin equals csSkin within the position bound (relative 1e-5); both forms are within 1e-5 of the CPU
JAGE_TEST(floor, captured_skinning_equals_cs_skin_within_the_position_bound) {
    jage::test::QuietDevices quiet;
    rn::SkinProbe probe = make_probe(1000, 24);
    auto target = probe;
    probe.morph = static_cast<std::uint32_t>(probe.palette.size() / 4 + 1);
    probe.palette.insert(probe.palette.end(), {1, 0, 0, 0, static_cast<float>(probe.weights.size()), 2, 1, 0, 0, 0, 0, 0});
    for (const auto i : {1u, 999u}) {
        probe.weights.push_back(i);
        for (const float v : {0.5f, 0.0f, 0.0f, 0.0f, 0.25f, 0.0f, 0.0f, 0.0f, -0.5f}) probe.weights.push_back(std::bit_cast<std::uint32_t>(v));
        target.source[i].px += 0.5f;
        target.source[i].ny += 0.25f;
        target.source[i].tz -= 0.5f;
    }
    const std::vector<double> cpu = cpu_skin(target);
    constexpr double kBound = 1e-5;
    std::vector<rn::GpuVertex> compute;
    if (std::unique_ptr<r::Device> dev = jage::test::create_native_device("floor-skin", true, "csSkin")) {
        bool captured = true, words = false;
        std::string error;
        JAGE_CHECK(rn::run_skin_probe(*dev, probe, compute, captured, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        const double d = deviation(compute, cpu, probe, words);
        std::printf("    %s %s: %.3g from the CPU\n", dev->capabilities().device_name.c_str(), captured ? "vsSkin captured" : "csSkin", d);
        JAGE_CHECK(words && d <= kBound);
        if (captured) compute.clear();
    }
    for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "the captured skin");
        if (dev == nullptr) continue;
        std::vector<rn::GpuVertex> got;
        bool captured = false, words = false;
        std::string error;
        JAGE_CHECK(rn::run_skin_probe(*dev, probe, got, captured, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(captured);
        const double d = deviation(got, cpu, probe, words);
        JAGE_CHECK(words && d <= kBound);
        double to_compute = -1;
        if (!compute.empty()) {
            to_compute = deviation(got, as_reference(compute), probe, words);
            JAGE_CHECK(words && to_compute <= kBound);
        }
        std::printf("    %s vsSkin captured: %.3g from the CPU, %.3g from csSkin%s\n", r::device_class_name(cls).data(), d, to_compute, compute.empty() ? " (no compute device here)" : "");
    }
}
