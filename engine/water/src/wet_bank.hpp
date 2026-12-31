#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "flow_asset.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/render.hpp"
#include "wake_render.hpp"

namespace jage::water::detail {

inline float bank_drying(ecs::World& world, const weather::Weather* sky, weather::RenderClock clock) {
    const weather::Wetness* wet = weather::find_wetness(world);
    weather::ResolvedWeather now{};
    now.wind_speed = 0;
    float sun = 0;
    if (sky != nullptr) {
        now = weather::resolve(*sky, clock.step, clock.hz);
        sun = weather::sun_on_ground(weather::find_sky(world), now, clock.step, clock.hz);
    }
    return weather::wet_rates(wet ? *wet : weather::Wetness{}, now, 0, sun).dries[0];
}

// Keep the high and the most recent mark through a succession of drops.
struct BankHistory {
    struct Mark { double level = 0, film = 0; };
    std::uint64_t world = 0;
    double seconds = -1, level = 0;
    Mark high, recent;
    void update(std::uint64_t id, double time, double height, float rate) {
        if (world != id || seconds < 0 || time < seconds) {
            high = recent = {};
        } else {
            const double left = high.film > 0 || recent.film > 0 ? core::detmath::exp(-static_cast<double>(rate) * (time - seconds)) : 1;
            for (Mark* m : {&high, &recent}) {
                m->film *= left;
                if (m->film < 0.01 || m->level <= height) *m = {};
            }
            if (level > height) {
                recent = {level, 1};
                if (high.film == 0 || level >= high.level) high = recent;
            }
        }
        world = id;
        seconds = time;
        level = height;
    }
    void write(renderer::WaterBank& b) const {
        b.marks[0] = high.film > 0 ? static_cast<float>(high.level - level) : 0;
        b.marks[1] = static_cast<float>(high.film);
        b.marks[2] = recent.film > 0 ? static_cast<float>(recent.level - level) : 0;
        b.marks[3] = static_cast<float>(recent.film);
    }
};

inline std::uint64_t bank_flow_key(const FlowView& flow, const Vec2& speed) {
    if (!flow.data) return 0;
    auto key = core::xxh64(&flow.shift, sizeof flow.shift, flow.data->generation);
    key = core::xxh64(&flow.to_field, sizeof flow.to_field, key);
    return core::xxh64(&speed, sizeof speed, key);
}

inline float bank_height(float waves, float speed) {
    return std::min(0.6f, 0.1f + waves + 0.04f * std::abs(speed));
}

// The first three rows hold vertices, the last the altitudes in plan and the inverse signed area.
inline void bank_face(float (&face)[4][4], const renderer::GpuVertex& a, const renderer::GpuVertex& b, const renderer::GpuVertex& c,
                      const renderer::WaterBank& box, const WaterRow* flow) {
    const float area = (b.px - a.px) * (c.pz - a.pz) - (b.pz - a.pz) * (c.px - a.px);
    if (!std::isfinite(area) || std::abs(area) < 1e-8f) return;
    const renderer::GpuVertex* corners[] = {&a, &b, &c};
    for (int i = 0; i < 3; ++i) {
        const auto& v = *corners[i];
        const auto& u = *corners[(i + 1) % 3];
        const auto& w = *corners[(i + 2) % 3];
        face[i][0] = v.px - box.lo[0];
        face[i][1] = v.py - box.lo[1];
        face[i][2] = v.pz - box.lo[2];
        if (flow != nullptr) {
            const float speed = flow->water.kind == WaterKind::River ? flow->water.flow_speed : 1.0f;
            schema::Vec3 velocity{v.tx * speed, 0, v.tz * speed};
            apply_current(*flow, {v.px, v.py, v.pz}, velocity);
            face[i][3] = 0.04f * std::hypot(velocity.x, velocity.z);
        }
        face[3][i] = std::abs(area) / std::hypot(u.px - w.px, u.pz - w.pz);
    }
    face[3][3] = 1.0f / area;
}

using BankList = std::vector<renderer::WaterBank>;
inline void bank_bounds(renderer::WaterBank& b, float x, float y, float z) {
    b.lo[0] = std::min(b.lo[0], x); b.lo[1] = std::min(b.lo[1], y); b.lo[2] = std::min(b.lo[2], z);
    b.hi[0] = std::max(b.hi[0], x); b.hi[1] = std::max(b.hi[1], y); b.hi[2] = std::max(b.hi[2], z);
}

// A ribbon stays in sweep order. A missed box skips both halves of a long reach.
inline void bank_reach(BankList& list, const LakeMesh& mesh, std::span<const std::uint32_t> indices, const WaterRow* flow) {
    if (indices.size() < 3) return;
    const std::size_t first = list.size();
    renderer::WaterBank b{};
    for (int i = 0; i < 3; ++i) { b.lo[i] = 1e30f; b.hi[i] = -1e30f; }
    if (indices.size() > 48) {
        list.emplace_back();
        const std::size_t half = (indices.size() / 12) * 6;
        bank_reach(list, mesh, indices.first(half), flow);
        bank_reach(list, mesh, indices.subspan(half), flow);
        for (std::size_t i = first + 1; i < list.size();) {
            const auto& part = list[i];
            bank_bounds(b, part.lo[0], part.lo[1], part.lo[2]);
            bank_bounds(b, part.hi[0], part.hi[1], part.hi[2]);
            i += std::max(std::size_t{1}, static_cast<std::size_t>(part.hi[3]));
        }
        b.hi[3] = static_cast<float>(list.size() - first);
        list[first] = b;
        return;
    }
    for (std::size_t k = 0; k + 2 < indices.size(); k += 6) {
        auto& leaf = list.emplace_back(b);
        const std::size_t count = k + 5 < indices.size() ? 6 : 3;
        for (const auto i : indices.subspan(k, count)) {
            const auto& v = mesh.vertices[i];
            bank_bounds(leaf, v.px, v.py, v.pz);
        }
        for (std::size_t i = 0; i < count; i += 3)
            bank_face(leaf.face[i / 3], mesh.vertices[indices[k + i]], mesh.vertices[indices[k + i + 1]], mesh.vertices[indices[k + i + 2]], leaf, flow);
    }
}

inline void bank_lake(BankList& list, const LakeMesh& mesh) {
    list.clear();
    if (mesh.indices.empty()) return;
    const std::size_t stride = mesh.indices[1];
    const auto& a = mesh.vertices.front();
    const auto& b = mesh.vertices[mesh.vertices.size() - stride];
    const auto& c = mesh.vertices[stride - 1];
    const auto& d = mesh.vertices.back();
    auto& box = list.emplace_back();
    for (int i = 0; i < 3; ++i) { box.lo[i] = 1e30f; box.hi[i] = -1e30f; }
    for (const auto* v : {&a, &b, &c, &d}) bank_bounds(box, v->px, v->py, v->pz);
    bank_face(box.face[0], a, b, c, box, nullptr);
    bank_face(box.face[1], c, b, d, box, nullptr);
}

// One value per list, made with its shape: a frame hashes no record.
inline std::uint64_t bank_key(const BankList& list) { return core::xxh64(list.data(), list.size() * sizeof(renderer::WaterBank), list.size()); }

// Adds one body's place and marks to WaterFrame::banks_key; the film alone moves no box.
inline void bank_frame_key(std::uint64_t& frame, std::uint64_t shape, const schema::Vec3& origin, const renderer::WaterBank& marks) {
    const float read[] = {origin.x, origin.y, origin.z, marks.marks[0], marks.marks[2]};
    const std::uint64_t part[] = {frame, shape};
    frame = core::xxh64(read, sizeof read, core::xxh64(part, sizeof part, 0)) | 1u;
}

inline void append_banks(renderer::WaterFrame& frame, const BankList& shapes, std::uint64_t key, const BankHistory& history, const schema::Vec3& origin, float height) {
    JAGE_PROFILE_ZONE("water.render.banks", "water");
    if (shapes.empty()) return;
    auto& out = frame.banks;
    for (const auto& shape : shapes) {
        auto& b = out.emplace_back(shape);
        b.lo[0] -= origin.x; b.lo[1] -= origin.y; b.lo[2] -= origin.z;
        b.hi[0] -= origin.x; b.hi[1] -= origin.y; b.hi[2] -= origin.z;
        b.lo[3] = height;
        history.write(b);
    }
    bank_frame_key(frame.banks_key, key, origin, out.back());
}

}  // namespace jage::water::detail
