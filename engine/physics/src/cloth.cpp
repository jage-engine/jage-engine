#include "jage/physics/cloth.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

#include "jolt.hpp"
#include "jage/core/profiler.hpp"

namespace jage::physics {
namespace {
std::unique_ptr<renderer::ClothSolver> make_cloth_body() { return std::make_unique<ClothBody>(); }
[[maybe_unused]] const bool g_cloth = (renderer::register_cloth_solver(&make_cloth_body), true);

using V = JPH::Vec3;
using Settings = JPH::SoftBodySharedSettings;
using Face = std::array<std::uint32_t, 3>;

V vec(schema::Vec3 p) { return {p.x, p.y, p.z}; }

float compliance(float stiffness) {
    return 0.00001f * (1.0f - stiffness) / std::max(stiffness, 0.00001f);
}

// ID-less bodies never enter this worker's broad phase.
JPH::PhysicsSystem& simulation() {
    struct World {
        detail::Layers layers;
        JPH::PhysicsSystem system;
        World() { system.Init(1, 1, 16, 16, layers, layers, layers); }
    };
    thread_local World world;
    return world.system;
}

struct Obstacle {
    V a, axis;
    float inverse_length_sq, radius;

    float share(V p) const { return std::clamp((p - a).Dot(axis) * inverse_length_sq, 0.0f, 1.0f); }
    V nearest(V p) const { return a + axis * share(p); }
};

float above(V position, const ClothGround& ground, float thickness) { return (position - vec(ground.point)).Dot(vec(ground.normal)) - thickness; }

// Which capsules a vertex can touch until it has gone `slack` from where that was looked up.
struct Reach {
    std::vector<std::array<JPH::Vec4, 8>> lanes;  // four capsules each: start, axis, 1 / length^2, radius with slack
    std::vector<V> from;
    std::vector<std::uint64_t> bits;
    std::size_t words = 0;
    float slack = 0;

    // travel: how far each capsule goes in the frame, or none
    void take(std::span<const Obstacle> capsules, std::span<const float> travel, float room) {
        slack = room;
        words = (capsules.size() + 63) / 64;
        lanes.clear();
        for (std::size_t k = 0; k < capsules.size(); k += 4) {
            float row[8][4];
            for (std::size_t c = 0; c < 4; ++c) {
                const std::size_t at = std::min(k + c, capsules.size() - 1);
                const auto& cap = capsules[at];
                const float far = (cap.radius + 1.05f * room + (travel.empty() ? 0.0f : travel[at])) * 1.001f;
                const float values[8] = {cap.a.GetX(), cap.a.GetY(), cap.a.GetZ(), cap.axis.GetX(), cap.axis.GetY(), cap.axis.GetZ(), cap.inverse_length_sq, k + c < capsules.size() ? far * far : -1.0f};
                for (std::size_t i = 0; i < 8; ++i) row[i][c] = values[i];
            }
            auto& lane = lanes.emplace_back();
            for (std::size_t i = 0; i < 8; ++i) lane[i] = JPH::Vec4(row[i][0], row[i][1], row[i][2], row[i][3]);
        }
    }

    void look(std::size_t vertex, V p) {
        using JPH::Vec4;
        from[vertex] = p;
        const Vec4 x = p.SplatX(), y = p.SplatY(), z = p.SplatZ();
        std::uint64_t* const out = bits.data() + vertex * words;
        std::fill_n(out, words, std::uint64_t{0});
        for (std::size_t k = 0; k < lanes.size(); ++k) {
            const auto& [ax, ay, az, dx, dy, dz, inverse, far] = lanes[k];
            const Vec4 px = x - ax, py = y - ay, pz = z - az;
            const Vec4 t = Vec4::sMin(Vec4::sMax((px * dx + py * dy + pz * dz) * inverse, Vec4::sZero()), Vec4::sOne());
            const Vec4 qx = px - dx * t, qy = py - dy * t, qz = pz - dz * t;
            const auto hit = static_cast<std::uint64_t>(Vec4::sLess(qx * qx + qy * qy + qz * qz, far).GetTrues());
            out[k / 16] |= hit << (k % 16 * 4);
        }
    }

    bool left(std::size_t vertex, V p) const { return (p - from[vertex]).LengthSq() > slack * slack; }
};

// ways: what each capsule's axis does a second at its start and beyond, or none. ground: what the vertex rests on, or none.
void exclude(JPH::SoftBodyVertex& v, std::size_t vertex, Reach& reach, std::span<const Obstacle> capsules, std::span<const Obstacle> ways, const ClothGround* ground) {
    if (reach.left(vertex, v.mPosition)) reach.look(vertex, v.mPosition);
    V last = V::sZero();
    for (int pass = 0; pass < 12; ++pass) {
        bool moved = false;
        for (std::size_t word = 0; word < reach.words; ++word) {
            const std::uint64_t& near = reach.bits[vertex * reach.words + word];
            for (std::uint64_t rest = near; rest != 0;) {
                const auto bit = static_cast<unsigned>(std::countr_zero(rest));
                const std::uint64_t after = bit == 63 ? 0 : ~std::uint64_t{0} << (bit + 1);
                rest &= after;
                const std::size_t k = word * 64 + bit;
                const auto& cap = capsules[k];
                const V centre = cap.nearest(v.mPosition), delta = v.mPosition - centre;
                if (delta.LengthSq() >= cap.radius * cap.radius) continue;
                const V normal = delta.NormalizedOr(cap.axis.NormalizedOr(V::sAxisY()).GetNormalizedPerpendicular());
                // Opposing projections can trap a particle on the line between overlapping axes.
                if (last.Dot(normal) < -0.95f) {
                    const V escape = normal.Cross(cap.axis).NormalizedOr(normal.GetNormalizedPerpendicular());
                    v.mPosition += escape * std::sqrt(std::max(0.0f, cap.radius * cap.radius - delta.LengthSq()) + 1e-8f);
                } else {
                    const V out = centre + normal * (cap.radius + 1e-6f), way = ways.empty() ? V::sZero() : ways[k].a + ways[k].axis * cap.share(centre);
                    // no room between the body and the ground: the cloth stays under it and goes along with it
                    if (ground != nullptr && above(out, *ground, 0) < 0) {
                        v.mVelocity = way;
                        continue;
                    }
                    v.mPosition = out;
                }
                const V way = ways.empty() ? V::sZero() : ways[k].a + ways[k].axis * cap.share(centre);
                v.mVelocity -= normal * std::min((v.mVelocity - way).Dot(normal), 0.0f);
                moved = true;
                last = normal;
                if (reach.left(vertex, v.mPosition)) {
                    reach.look(vertex, v.mPosition);
                    rest = near & after;
                }
            }
        }
        if (!moved) break;
    }
}

// A vertex that starts a frame this many metres below its ground hangs beside an edge and stays free.
constexpr float kBesideGround = 0.03f;
constexpr float kSlack = 0.04f;  // metres a vertex goes before its capsules are looked up anew
constexpr float kSkinDrag = 0.3f, kFaceDrag = 0.9f, kWind = 3;  // per second along the cloth, per metre across it, per second in the wind
constexpr float kWeight = 0.8f;  // kilograms a square metre those three stand for

void rest_on(JPH::SoftBodyVertex& v, const ClothGround& ground, float thickness) {
    const V normal = vec(ground.normal);
    const float height = above(v.mPosition, ground, thickness);
    if (height >= 0) return;
    v.mPosition -= normal * height;
    const float into = v.mVelocity.Dot(normal);
    const V along = v.mVelocity - normal * into;
    v.mVelocity = along * 0.7f + normal * std::max(into, 0.0f);
}
}  // namespace

struct ClothBody::State {
    JPH::Body* body = nullptr;
    std::vector<V> rest, normal;
    std::vector<Face> faces;
    std::vector<std::uint32_t> particle, source;
    std::vector<float> side;
    std::vector<Obstacle> obstacles, before, now, ways;
    std::vector<float> travel;  // how far each capsule goes in this frame
    Reach reach;
    std::vector<std::int32_t> patch;  // the ground under a vertex, or -1
    std::vector<float> floor;         // the height over it that the vertex may not go under in this frame
    std::vector<JPH::Mat44> posed, mixed;
    std::vector<JPH::Mat44> targets;
    float thickness = 0, light = 1;
    bool reset = true;
    float wake = 0, rate = 0, span = 1;

    ~State() { if (body) simulation().GetBodyInterface().DestroyBodyWithoutID(body); }

    void update_normals(const auto& position) {
        normal.assign(rest.size(), V::sZero());
        for (const auto& [a, b, c] : faces) {
            const V n = (position(b) - position(a)).Cross(position(c) - position(a));
            normal[a] += n;
            normal[b] += n;
            normal[c] += n;
        }
        for (auto& n : normal) n = n.NormalizedOr(V::sAxisZ());
    }

    // A nonlinear wake oscillator, with shedding rate set by relative flow and panel span.
    void advance_wake(float flow, float incident, float dt) {
        const float omega = std::min(40.0f, 1.256637f * flow / span);
        if (omega < 0.1f || incident < 1e-5f) { wake = rate = 0; return; }
        if (rate == 0 && wake == 0) rate = std::min(1.0f, incident);
        const float h = dt * omega * 0.25f;
        for (int i = 0; i < 4; ++i) {
            rate += h * (0.4f * (1 - wake * wake) * rate - wake);
            wake += h * rate;
        }
    }
};

ClothBody::ClothBody() = default;
ClothBody::~ClothBody() = default;

bool ClothBody::create(std::span<const schema::Vec3> rest, std::span<const std::uint32_t> indices,
                       std::span<const float> travel, const ClothMaterial& material, std::span<const ClothWeights> weights) {
    state_.reset();
    if (rest.empty() || rest.size() > 1000000 || travel.size() != rest.size() || indices.empty() || indices.size() % 3 != 0 ||
        (!weights.empty() && weights.size() != rest.size())) return false;
    detail::ensure_jolt();
    auto s = std::make_unique<State>();
    s->thickness = material.thickness;
    s->light = kWeight / material.weight;
    std::map<std::tuple<float, float, float, ClothWeights>, std::uint32_t> particles;
    std::vector<float> limits;
    V lo = vec(rest.front()), hi = lo;
    for (std::uint32_t i = 0; i < rest.size(); ++i) {
        const auto p = rest[i];
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !std::isfinite(travel[i]) || travel[i] < 0) return false;
        ClothWeights key = weights.empty() ? ClothWeights{} : weights[i];
        for (auto& [joint, weight] : key) {
            if (!std::isfinite(weight) || weight < 0) return false;
            if (weight == 0) joint = 0;
        }
        std::sort(key.begin(), key.end());
        const auto [it, fresh] = particles.try_emplace(std::tuple{p.x, p.y, p.z, key}, static_cast<std::uint32_t>(s->rest.size()));
        s->particle.push_back(it->second);
        if (!fresh) { limits[it->second] = std::min(limits[it->second], travel[i]); continue; }
        limits.push_back(travel[i]);
        s->source.push_back(i);
        s->rest.push_back(vec(p));
        lo = V::sMin(lo, vec(p));
        hi = V::sMax(hi, vec(p));
    }
    s->span = std::max(0.01f, (hi - lo).ReduceMax());
    s->targets.resize(s->rest.size());
    JPH::Ref<Settings> settings = new Settings();
    for (std::uint32_t i = 0; i < s->rest.size(); ++i) {
        const auto p = rest[s->source[i]];
        settings->mVertices.emplace_back(JPH::Float3(p.x, p.y, p.z), JPH::Float3(0, 0, 0), limits[i] == 0 ? 0.0f : 1.0f);
        settings->mInvBindMatrices.emplace_back(i, JPH::Mat44::sIdentity());
        Settings::Skinned skin(i, limits[i], limits[i], 0);
        skin.mWeights[0] = Settings::SkinWeight(i, 1);
        settings->mSkinnedConstraints.push_back(skin);
    }
    std::set<Face> seen;
    std::vector<V> split(rest.size(), V::sZero());
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        Face f{};
        for (std::size_t k = 0; k < 3; ++k) {
            if (indices[i + k] >= rest.size()) return false;
            f[k] = s->particle[indices[i + k]];
        }
        const auto [a, b, c] = f;
        const V n = (s->rest[b] - s->rest[a]).Cross(s->rest[c] - s->rest[a]);
        if (n.LengthSq() <= 1e-20f) continue;
        for (std::size_t k = 0; k < 3; ++k) split[indices[i + k]] += n;
        std::sort(f.begin(), f.end());
        if (!seen.insert(f).second) continue;
        s->faces.push_back({a, b, c});
        settings->AddFace(Settings::Face(a, b, c));
    }
    if (settings->mFaces.empty()) return false;
    s->update_normals([&](auto i) { return s->rest[i]; });
    for (std::size_t i = 0; i < split.size(); ++i) s->side.push_back(split[i].Dot(s->normal[s->particle[i]]) < 0 ? -1.0f : 1.0f);
    const Settings::VertexAttributes attributes(compliance(material.stretch), compliance(material.shear), compliance(material.bend));
    settings->CreateConstraints(&attributes, 1);
    settings->Optimize();
    JPH::SoftBodyCreationSettings config(settings, JPH::RVec3::sZero(), JPH::Quat::sIdentity(), detail::object_layer(0, 0, true));
    config.mUpdatePosition = false;
    config.mAllowSleeping = false;
    config.mLinearDamping = material.damping;
    config.mVertexRadius = material.thickness;
    s->body = simulation().GetBodyInterface().CreateSoftBodyWithoutID(config);
    if (!s->body) return false;
    state_ = std::move(s);
    return true;
}

void ClothBody::normals(std::span<schema::Vec3> result) const {
    if (!state_ || result.size() != state_->particle.size()) return;
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = detail::from_jolt(state_->normal[state_->particle[i]] * state_->side[i]);
}

float ClothBody::step(std::span<const schema::Vec3> skin, std::span<const ClothCapsule> capsules, const scene::Mat4& moved,
                      schema::Vec3 wind, schema::Vec3 gravity, float dt, bool coarse, std::span<schema::Vec3> result,
                      std::span<const ClothGround> ground, float metres) {
    JAGE_PROFILE_ZONE("cloth.solve", "physics");
    if (!state_ || skin.size() != state_->particle.size() || result.size() != skin.size()) return 0;
    State& s = *state_;
    auto& motion = *static_cast<JPH::SoftBodyMotionProperties*>(s.body->GetMotionProperties());
    auto& vertices = motion.GetVertices();
    const V air = vec(wind);
    // The particles keep their place and speed in the world while the mesh goes on under them.
    const JPH::Mat44 m(JPH::Vec4(moved.m[0], moved.m[1], moved.m[2], 0), JPH::Vec4(moved.m[4], moved.m[5], moved.m[6], 0),
                       JPH::Vec4(moved.m[8], moved.m[9], moved.m[10], 0), JPH::Vec4(moved.m[12], moved.m[13], moved.m[14], 1));
    const bool fresh = s.reset || dt <= 0, travels = !fresh && m != JPH::Mat44::sIdentity();
    const int iterations = coarse ? 2 : 5, steps = fresh || (capsules.empty() && ground.empty()) ? 1 : iterations;
    JPH::TempAllocatorMalloc scratch;
    if (travels) {
        for (std::size_t i = 0; i < vertices.size(); ++i) s.targets[i] = JPH::Mat44::sTranslation(m * (s.rest[i] + s.targets[i].GetTranslation()) - s.rest[i]);
        if (steps == 1) motion.SkinVertices(JPH::RMat44::sIdentity(), s.targets.data(), static_cast<unsigned>(s.targets.size()), false, scratch);
        const float kept = std::max(0.05f, 1 - motion.GetLinearDamping() * dt);
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            auto& v = vertices[i];
            const V before = v.mPosition;
            v.mPosition = m * before;
            s.normal[i] = m.Multiply3x3(s.normal[i]);
            // the material damps what the cloth does against the mesh, not the way they go together
            v.mVelocity = m.Multiply3x3(v.mVelocity) + (before - v.mPosition) * ((1 - kept) / (kept * dt));
        }
    }
    if (steps > 1) s.posed = s.targets;
    float incidence = 0, flow = 0;
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        s.targets[i] = JPH::Mat44::sTranslation(vec(skin[s.source[i]]) - s.rest[i]);
        const V relative = air - vertices[i].mVelocity;
        incidence += std::abs(s.normal[i].Dot(relative));
        flow += relative.Length();
    }
    const float count = static_cast<float>(vertices.size());
    if (dt <= 0 || air.LengthSq() == 0) s.wake = s.rate = 0;
    else s.advance_wake(flow / count, incidence / count, dt);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        auto& v = vertices[i];
        if (v.mInvMass == 0) continue;
        const V relative = air - v.mVelocity;
        const V n = s.normal[i];
        const float pressure = n.Dot(relative);
        // the air holds what goes through it with its face, by the square of the speed, and hardly what slides along itself
        const V across = n * n.Dot(v.mVelocity);
        const float slides = std::min(1.0f, kSkinDrag * s.light * dt), faces = std::min(1.0f, (kSkinDrag + kFaceDrag * across.Length() * metres) * s.light * dt);
        const V held = across * faces + (v.mVelocity - across) * slides;
        if (air.LengthSq() > 0) {
            const float projected = std::abs(pressure) / std::max(relative.Length(), 1e-6f);
            const float exposure = 0.5f * (projected + incidence / std::max(flow, 1e-6f));
            v.mVelocity += air * (exposure * (1 + 0.25f * s.wake) * std::min(1.0f, kWind * s.light * dt));
        }
        v.mVelocity -= held;
    }
    s.reset = false;
    std::swap(s.before, s.obstacles);
    if (fresh || s.before.size() != capsules.size()) s.before.clear();
    for (auto& cap : s.before) {
        cap.a = m * cap.a;
        cap.axis = m.Multiply3x3(cap.axis);
    }
    const auto capsule = [](V a, V axis, float radius) { return Obstacle{a, axis, 1 / std::max(axis.LengthSq(), 1e-12f), radius}; };
    s.obstacles.clear();
    s.ways.clear();
    s.travel.clear();
    for (const auto& cap : capsules) s.obstacles.push_back(capsule(vec(cap.a), vec(cap.b) - vec(cap.a), cap.radius + s.thickness));
    for (std::size_t k = 0; k < s.before.size(); ++k) {
        const V start = s.obstacles[k].a - s.before[k].a, axis = s.obstacles[k].axis - s.before[k].axis;
        s.ways.push_back({start / dt, axis / dt, 0, 0});
        s.travel.push_back(std::max(start.Length(), (start + axis).Length()));
    }
    if (dt > 0) {
        motion.SetNumIterations(static_cast<unsigned>(steps > 1 ? 1 : iterations));
        simulation().SetGravity(vec(gravity));
    }
    s.patch.assign(ground.empty() ? 0 : vertices.size(), 0);
    s.floor.resize(s.patch.size());
    const V up = -vec(gravity).NormalizedOr(V::sZero());
    for (std::size_t i = 0; i < s.patch.size(); ++i) {
        float nearest = 0;
        for (std::size_t k = 0; k < ground.size(); ++k) {
            const V away = vertices[i].mPosition - vec(ground[k].point);
            const float far = (away - up * away.Dot(up)).LengthSq();
            if (k == 0 || far < nearest) { nearest = far; s.patch[i] = static_cast<std::int32_t>(k); }
        }
        const float height = above(vertices[i].mPosition, ground[static_cast<std::size_t>(s.patch[i])], s.thickness);
        if (height * metres < -kBesideGround) s.patch[i] = -1;
        s.floor[i] = std::min(0.0f, height) * 0.9f;  // one that is under it comes up softly, or an edge makes it chatter
    }
    // Contacts are solved in every iteration, or the neighbours pull a caught vertex back through the limb.
    for (int step = 1; step <= steps; ++step) {
        const float w = static_cast<float>(step) / static_cast<float>(steps);
        const auto& pose = step == steps ? s.targets : s.mixed;
        if (step < steps) {
            s.mixed.resize(s.targets.size());
            for (std::size_t i = 0; i < s.mixed.size(); ++i) {
                const V a = s.posed[i].GetTranslation();
                s.mixed[i] = JPH::Mat44::sTranslation(a + (s.targets[i].GetTranslation() - a) * w);
            }
        }
        motion.SkinVertices(JPH::RMat44::sIdentity(), pose.data(), static_cast<unsigned>(pose.size()), fresh, scratch);
        if (dt > 0) motion.CustomUpdate(dt / static_cast<float>(steps), *s.body, simulation());
        if (s.obstacles.empty() && ground.empty()) continue;
        s.now = s.obstacles;
        if (step < steps) for (std::size_t k = 0; k < s.before.size(); ++k) {
            const auto &a = s.before[k], &b = s.obstacles[k];
            s.now[k] = capsule(a.a + (b.a - a.a) * w, a.axis + (b.axis - a.axis) * w, b.radius);
        }
        JAGE_PROFILE_ZONE("cloth.contacts", "physics");
        if (step == 1) {
            s.reach.take(s.now, s.travel, kSlack / metres);
            s.reach.from.resize(vertices.size());
            s.reach.bits.resize(vertices.size() * s.reach.words);
            for (std::size_t i = 0; i < vertices.size(); ++i) s.reach.look(i, vertices[i].mPosition);
        }
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            auto& v = vertices[i];
            if (v.mInvMass == 0) continue;
            const ClothGround* under = !ground.empty() && s.patch[i] >= 0 ? &ground[static_cast<std::size_t>(s.patch[i])] : nullptr;
            exclude(v, i, s.reach, s.now, s.ways, under);
            if (under != nullptr) rest_on(v, *under, s.thickness + s.floor[i]);
        }
    }
    float fastest = 0;
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        auto& v = vertices[i];
        if (v.mInvMass == 0) v.mPosition = vec(skin[s.source[i]]);
        else fastest = std::max(fastest, (v.mPosition - vec(result[s.source[i]])).LengthSq());
    }
    s.update_normals([&](auto i) { return vertices[i].mPosition; });
    for (std::size_t i = 0; i < result.size(); ++i) result[i] = detail::from_jolt(vertices[s.particle[i]].mPosition);
    return dt > 0 ? std::sqrt(fastest) / dt : 0;
}
}  // namespace jage::physics
