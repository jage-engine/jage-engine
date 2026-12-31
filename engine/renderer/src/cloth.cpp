// source: own, manual 15 "Cloth vertices"
#include "jage/renderer/cloth.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/file_format.hpp"
#include "shape_palette.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"
#include "jage/core/probes.hpp"

using ClothAsset = jage::renderer::ClothAsset;
using ClothBone = jage::renderer::ClothBone;
JAGE_STRUCT_IMPL(ClothBone, 1) {
    JAGE_FIELD(joint).doc("Index in the mesh joint palette");
    JAGE_FIELD(a).doc("First capsule centre in bone space");
    JAGE_FIELD(b).doc("Second capsule centre in bone space");
    JAGE_FIELD(radius).range(0, 100);
}
using Cloth = jage::renderer::Cloth;
JAGE_SCHEMA_IMPL(Cloth, 1, true) {
    JAGE_FIELD(asset).doc("The .cloth.json asset for this MeshRenderer");
    JAGE_FIELD(wind_scale).range(0, 10).doc("Multiplier on scene wind");
    JAGE_FIELD(enabled).doc("Turn off to draw the unmodified mesh");
    JAGE_FIELD(ground).doc("The cloth lies on the static colliders under it instead of falling through them");
}
JAGE_STRUCT_IMPL(ClothAsset, 1) {
    JAGE_FIELD(bone_radius).range(0, 1).doc("Radius for unweighted skeleton segments without authored capsules. Zero disables automatic capsules");
    JAGE_FIELD(primitive).doc("Zero-based mesh primitive to simulate");
    JAGE_FIELD(channel).range(0, 3).doc("Pin weights from vertex colour R, G, B or A (0 to 3)");
    JAGE_FIELD(max_distance).range(0, 100).doc("Travel of an unpinned vertex in mesh units");
    JAGE_FIELD(stretch).range(0, 1);
    JAGE_FIELD(shear).range(0, 1);
    JAGE_FIELD(bend).range(0, 1);
    JAGE_FIELD(damping).range(0, 30).doc("Velocity decay per second");
    JAGE_FIELD(thickness).range(0, 1).doc("Clearance from the avatar in mesh units");
    JAGE_FIELD(gust).range(0, 1).doc("Gust amplitude relative to scene wind");
    JAGE_FIELD(weight).range(0.05, 10).doc("Kilograms per square metre: 0.1 for silk, 0.8 for a cloak, 2 for a lined cape. The air moves a heavy cloth less");
    JAGE_FIELD(lod_distance).range(0, 10000).doc("Distance for reduced solver iterations");
    JAGE_FIELD(sleep_distance).range(0, 10000).doc("Distance for skin only");
    JAGE_FIELD(pins).doc("Painted vertex weights in mesh order, 1 follows the skin exactly. Clear to use vertex colours");
    JAGE_FIELD(capsules).doc("Capsules in bone space, or in mesh space for a static support");
}

namespace jage::renderer {
namespace {
using schema::Vec3;
ClothSolverFactory solver_factory = nullptr;
constinit ClothGroundRay ground_ray = nullptr;
constexpr float kClothJump = 3;  // metres

bool finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
bool unit(float v) { return v >= 0 && v <= 1; }
bool same(Vec3 p, Vec3 q) { return p.x == q.x && p.y == q.y && p.z == q.z; }

void rebuild(assets::MeshPrimitive& m, std::span<const Vec3> normals) {
    JAGE_PROFILE_ZONE("cloth.frames", "renderer");
    m.normals.resize(normals.size());
    for (std::size_t i = 0; i < normals.size(); ++i) {
        const auto n = normals[i];
        m.normals[i] = {n.x, n.y, n.z};
    }
    assets::generate_tangents(m);
    m.bounds_min = m.bounds_max = m.positions.front();
    for (const auto& p : m.positions) {
        auto& lo = m.bounds_min;
        auto& hi = m.bounds_max;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
}
}  // namespace

void register_cloth_solver(ClothSolverFactory factory) noexcept { solver_factory = factory; }
void register_cloth_ground(ClothGroundRay ray) noexcept { ground_ray = ray; }
ClothGroundRay cloth_ground() noexcept { return ground_ray; }

bool cloth_region(assets::Database& db, PreparedCloth& asset, std::string& error) {
    std::vector<assets::MeshPrimitive> parts;
    core::Sha256 hash;
    if (!assets::load_model_primitives(db, assets::AssetId{asset.mesh}, parts, hash, error)) return false;
    if (asset.settings.primitive >= parts.size()) { error = "Cloth primitive is outside the mesh"; return false; }
    const auto& part = parts[asset.settings.primitive];
    const auto key = assets::mesh_derivation_key(hash, part.name, {}).hex();
    if (!asset.key.empty() && asset.key != key && !asset.settings.pins.empty()) {
        error = "Cloth mesh changed. Recreate the painted weights on the new mesh";
        return false;
    }
    asset.key = key;
    asset.region = part;  // the full level as it is, so a cloth waits for no other
    if (!asset.region.joints.empty()) {
        assets::MeshSkin skin;
        if (!assets::load_model_skin(db, assets::AssetId{asset.mesh}, skin, error)) return false;
        asset.joints = std::move(skin.joints);
        asset.parents = std::move(skin.parents);
    }
    return true;
}

std::vector<ClothBone> fit_cloth_capsules(std::vector<std::vector<assets::SkinSpot>> skin, std::span<const int> parents, std::span<const scene::Mat4> inverse_bind) {
    std::vector<ClothBone> out;
    if (parents.size() != skin.size() || inverse_bind.size() != skin.size()) return out;
    const auto extent = [](const std::vector<assets::SkinSpot>& spots, Vec3& lo, Vec3& hi) {
        for (const auto& s : spots) {
            lo = {std::min(lo.x, s.at.x), std::min(lo.y, s.at.y), std::min(lo.z, s.at.z)};
            hi = {std::max(hi.x, s.at.x), std::max(hi.y, s.at.y), std::max(hi.z, s.at.z)};
        }
        return std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z, 0.0f});
    };
    Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
    float size = 0;
    for (const auto& spots : skin) size = extent(spots, lo, hi);
    std::vector<std::pair<int, std::size_t>> order;
    for (std::size_t j = 0; j < skin.size(); ++j) {
        int depth = 0;
        for (int p = parents[j]; p >= 0 && static_cast<std::size_t>(p) < skin.size() && depth < 512; p = parents[static_cast<std::size_t>(p)]) ++depth;
        order.emplace_back(-depth, j);
    }
    std::sort(order.begin(), order.end());
    for (const auto& [depth, j] : order) {
        Vec3 a{1e9f, 1e9f, 1e9f}, b{-1e9f, -1e9f, -1e9f};
        if (skin[j].empty() || depth == 0 || extent(skin[j], a, b) >= 0.06f * size) continue;
        auto& to = skin[static_cast<std::size_t>(parents[j])];
        to.insert(to.end(), skin[j].begin(), skin[j].end());
        skin[j].clear();
    }
    for (std::size_t j = 0; j < skin.size(); ++j) {
        const auto fit = assets::skin_section(skin[j], 0.95f, 0.9f);
        if (!(fit.area > 0)) continue;
        const float wide = fit.wide, flat = fit.flat;
        const Vec3 middle{fit.middle.x, fit.middle.y, fit.middle.z}, way{fit.way.x, fit.way.y, fit.way.z}, side{fit.side.x, fit.side.y, fit.side.z};
        // a chest is wider than deep: capsules side by side
        const bool broad = wide > 1.25f * flat && wide > 0.04f * size;
        const float radius = broad ? std::max(flat, wide / 3) : fit.round;
        if (!(radius > 0.005f * size)) continue;
        int count = 1;
        while (broad && static_cast<float>(count - 1) * radius < 2 * (wide - radius)) ++count;
        const float half = std::max(0.0f, (fit.to - fit.from) * 0.5f - radius), centre = (fit.from + fit.to) * 0.5f;
        const auto& bind = inverse_bind[j];
        // a limb reaches round the joints at its ends, or a bent elbow stands out between two capsules
        float from = centre - half, to = centre + half;
        for (std::size_t k = 0; !broad && k < skin.size(); ++k) {
            if (k != j && (parents[k] != static_cast<int>(j) || skin[k].empty())) continue;
            const Vec3 end = inverse_bind[k].inverse().transform_point({}), at{end.x - middle.x, end.y - middle.y, end.z - middle.z};
            const float t = scene::dot(at, way);
            if (t < fit.from - radius || t > fit.to + radius || std::hypot(at.x - way.x * t, at.y - way.y * t, at.z - way.z * t) > radius) continue;
            from = std::min(from, t);
            to = std::max(to, t);
        }
        const float scale = std::sqrt(bind.m[0] * bind.m[0] + bind.m[1] * bind.m[1] + bind.m[2] * bind.m[2]);
        for (int k = 0; k < count; ++k) {
            const float off = count == 1 ? 0 : (wide - radius) * (2 * static_cast<float>(k) / static_cast<float>(count - 1) - 1);
            const auto end = [&](float t) {
                return bind.transform_point({middle.x + way.x * t + side.x * off, middle.y + way.y * t + side.y * off, middle.z + way.z * t + side.z * off});
            };
            out.push_back({static_cast<std::uint32_t>(j), end(from), end(to), radius * scale});
        }
    }
    return out;
}

bool fit_cloth(assets::Database& db, std::span<const std::uint64_t> meshes, schema::Quat bone_frame, PreparedCloth& asset, std::string& error) {
    assets::MeshSkin own;
    if (!assets::load_model_skin(db, assets::AssetId{asset.mesh}, own, error)) return false;
    const auto mat = [](const assets::Mat4& m) { scene::Mat4 r; std::copy(std::begin(m.m), std::end(m.m), std::begin(r.m)); return r; };
    std::vector<scene::Mat4> inverse_bind;
    for (const auto& m : own.inverse_bind) inverse_bind.push_back(mat(m));
    std::vector<std::vector<assets::SkinSpot>> spots(own.joints.size());
    std::vector<std::uint64_t> done;
    for (const auto mesh : meshes) {
        if (std::find(done.begin(), done.end(), mesh) != done.end()) continue;
        done.push_back(mesh);
        if (!assets::skin_spots(db, assets::AssetId{mesh}, own.joints, spots, error, mesh == asset.mesh ? asset.settings.primitive : 0xffffffffu)) return false;
    }
    for (std::size_t j = 0; j < spots.size(); ++j) {
        const auto place = inverse_bind[j].inverse();
        for (auto& spot : spots[j]) {
            const Vec3 at = place.transform_point({spot.at.x, spot.at.y, spot.at.z});
            spot.at = {at.x, at.y, at.z};
        }
    }
    auto fitted = fit_cloth_capsules(std::move(spots), own.parents, inverse_bind);
    if (fitted.empty()) { error = "No skinned mesh beside the cloth shares its joints"; return false; }
    const auto turn = scene::Mat4::rotation(bone_frame);
    asset.settings.capsules.clear();
    for (auto& cap : fitted) {
        cap.a = turn.transform_point(cap.a);
        cap.b = turn.transform_point(cap.b);
        asset.settings.capsules.push_back(cap);
    }
    asset.settings.bone_radius = 0;
    return true;
}

core::json::Value cloth_json(const PreparedCloth& asset) {
    using core::json::Value;
    return Value(core::json::Object{{"format", Value("jage-cloth")}, {"version", Value(std::int64_t{1})},
        {"mesh", Value(assets::AssetId{asset.mesh}.str())}, {"derivation", Value(asset.key)},
        {"settings", schema::to_json(*schema::find_type("ClothAsset"), &asset.settings)}});
}

bool load_cloth(assets::Database& db, const scene::Entity& entity, PreparedCloth& asset, std::string& error) {
    using namespace core::json;
    const auto field = [](const Value& v, std::string_view name) {
        const auto* f = v.find(name);
        return f && f->type() == Type::String ? f->as_string() : std::string{};
    };
    const auto c = entity.components.find("Cloth"), mr = entity.components.find("MeshRenderer");
    if (c == entity.components.end() || mr == entity.components.end()) { error = "Select a Cloth with MeshRenderer"; return false; }
    const auto id = assets::AssetId::parse(field(c->second, "asset"));
    const auto manifest = db.manifest_snapshot();
    const auto* entry = manifest->find(id);
    if (!entry || !entry->path.ends_with(".cloth.json")) { error = "Select a .cloth.json asset"; return false; }
    asset.id = id.value;
    asset.path = entry->path;
    asset.mesh = assets::AssetId::parse(field(mr->second, "mesh")).value;
    Value v;
    ParseError pe;
    std::string text;
    const bool read = platform::read_text(db.checked_file(asset.path), text) && parse(text, v, pe);
    if (read && core::newer_format(v, "jage-cloth", error)) { error = asset.path + ": " + error; return false; }
    if (!read || field(v, "format") != "jage-cloth" ||
        !v.find("version") || !v.find("version")->is_number() || v.find("version")->as_double() != 1 ||
        field(v, "mesh") != assets::AssetId{asset.mesh}.str() || !v.find("settings")) {
        error = "Expected jage-cloth version 1 for this mesh in " + asset.path;
        return false;
    }
    asset.read_as = core::content_hash(text);
    asset.key = field(v, "derivation");
    std::vector<schema::Issue> issues;
    if (asset.key.empty() || !schema::from_json(*schema::find_type("ClothAsset"), *v.find("settings"), &asset.settings, issues)) {
        error = "Invalid cloth settings in " + asset.path;
        return false;
    }
    return cloth_region(db, asset, error);
}

float pin_weight(const ClothAsset& c, const assets::MeshPrimitive& mesh, std::size_t i) {
    if (i < c.pins.size()) return c.pins[i];
    if (i >= mesh.colors.size()) return 0;
    const auto& v = mesh.colors[i];
    const float rgba[] = {v.x, v.y, v.z, v.w};
    return std::clamp(rgba[c.channel % 4], 0.0f, 1.0f);
}

bool ClothSurface::bind(const assets::MeshPrimitive& mesh, const ClothAsset& c) {
    rest_.clear();
    if (!solver_factory || !assets::primitive_consistent(mesh) || mesh.positions.empty() || mesh.positions.size() > 1000000 ||
        (!c.pins.empty() && c.pins.size() != mesh.positions.size()) || c.channel > 3 || !(c.max_distance >= 0 && c.max_distance <= 100) ||
        !unit(c.stretch) || !unit(c.shear) || !unit(c.bend) || !(c.damping >= 0 && c.damping <= 30) || !unit(c.thickness) || !(c.weight >= 0.05f && c.weight <= 10)) return false;
    std::vector<float> travel;
    std::vector<Vec3> rest;
    for (std::size_t i = 0; i < mesh.positions.size(); ++i) {
        const auto& p = mesh.positions[i];
        const float pin = pin_weight(c, mesh, i);
        if (!unit(pin)) return false;
        rest.push_back({p.x, p.y, p.z});
        travel.push_back((1 - pin) * c.max_distance);
    }
    std::vector<ClothWeights> weights;
    if (!mesh.joints.empty()) {
        weights.resize(rest.size());
        for (std::size_t i = 0; i < rest.size(); ++i) for (std::size_t k = 0; k < 4; ++k) {
            const auto at = i * 4 + k;
            weights[i][k] = {mesh.joints[at], mesh.weights[at]};
            if (!mesh.joints1.empty()) weights[i][k + 4] = {mesh.joints1[at], mesh.weights1[at]};
        }
    }
    body_ = solver_factory();
    if (!body_ || !body_->create(rest, mesh.indices, travel, {c.stretch, c.shear, c.bend, c.damping, c.thickness, c.weight}, weights)) return false;
    normals_.resize(rest.size());
    palette_.clear();
    rest_ = std::move(rest);
    mesh_ = mesh;
    base_ = rest_;
    shapes_ = std::move(mesh_.shapes);
    mesh_.shapes.clear();
    shape_ends_.clear();
    shape_weights_.clear();
    shape_changed_ = false;
    for (std::size_t i = 0; i < shapes_.size(); ++i) {
        if (i == 0 || shapes_[i].name != shapes_[i - 1].name) shape_ends_.push_back(i);
        ++shape_ends_.back();
    }
    targets_ = points_ = rest_;
    previous_.clear();
    last_ = -1;
    calm_ = 0;
    sleeping_ = distant_ = false;
    return true;
}

std::pair<Vec3, Vec3> ClothSurface::box() const noexcept {
    const auto& points = points_.empty() ? rest_ : points_;
    if (points.empty()) return {};
    std::pair<Vec3, Vec3> out{points.front(), points.front()};
    for (const auto& p : points) {
        out.first = {std::min(out.first.x, p.x), std::min(out.first.y, p.y), std::min(out.first.z, p.z)};
        out.second = {std::max(out.second.x, p.x), std::max(out.second.y, p.y), std::max(out.second.z, p.z)};
    }
    return out;
}

void ClothSurface::shape(std::span<const float> weights) {
    if (weights.size() != shape_ends_.size() || std::ranges::equal(weights, shape_weights_)) return;
    shape_weights_.assign(weights.begin(), weights.end());
    rest_ = base_;
    each_shape_frame(shape_ends_, weights, [&](std::size_t k) { return shapes_[k].threshold; }, [&](std::size_t k, float c) {
        for (const auto& d : shapes_[k].deltas) {
            auto& p = rest_[d.vertex];
            p = {p.x + c * d.position.x, p.y + c * d.position.y, p.z + c * d.position.z};
        }
    });
    shape_changed_ = true;
}

bool ClothSurface::update(const ClothAsset& c, std::span<const scene::Mat4> palette, std::span<const ClothCapsule> capsules,
                          Vec3 wind, Vec3 gravity, double time, float distance, unsigned influences, const scene::Mat4& moved,
                          std::span<const ClothGround> ground, float metres) {
    JAGE_PROFILE_ZONE("cloth.present", "renderer");
    if (rest_.empty() || !finite(wind) || !finite(gravity) || !std::isfinite(time) || !unit(c.gust)) return false;
    if (palette.empty() && !c.capsules.empty()) {
        support_.assign(capsules.begin(), capsules.end());
        for (const auto& cap : c.capsules) support_.push_back({cap.a, cap.b, cap.radius});
        capsules = support_;
    }
    bool moving = previous_.size() != capsules.size();
    for (std::size_t i = 0; i < capsules.size(); ++i) {
        const auto& cap = capsules[i];
        if (!finite(cap.a) || !finite(cap.b) || !std::isfinite(cap.radius) || cap.radius < 0) return false;
        moving = moving || !same(cap.a, previous_[i].a) || !same(cap.b, previous_[i].b) || cap.radius != previous_[i].radius;
    }
    previous_.assign(capsules.begin(), capsules.end());
    if (palette.empty() && (!mesh_.joints.empty() || shape_changed_)) {
        for (std::size_t i = 0; i < targets_.size(); ++i) moving = moving || !same(targets_[i], rest_[i]);
        targets_ = rest_;
    }
    const bool pose_changed = shape_changed_ || palette_.size() != palette.size() || influences_ != influences ||
        !std::equal(palette.begin(), palette.end(), palette_.begin(), [](const auto& a, const auto& b) {
            return std::equal(std::begin(a.m), std::end(a.m), std::begin(b.m));
        });
    if (!mesh_.joints.empty() && !palette.empty() && pose_changed) {
        const unsigned count = std::min(influences, mesh_.joints1.empty() ? 4u : 8u);
        for (std::size_t i = 0; i < rest_.size(); ++i) {
            Vec3 p{};
            float sum = 0;
            for (unsigned k = 0; k < count; ++k) {
                const auto at = i * 4 + k % 4;
                const float weight = (k < 4 ? mesh_.weights : mesh_.weights1)[at];
                if (weight <= 0) continue;
                const auto joint = (k < 4 ? mesh_.joints : mesh_.joints1)[at];
                if (joint >= palette.size()) return false;
                const Vec3 v = palette[joint].transform_point(rest_[i]);
                p.x += v.x * weight;
                p.y += v.y * weight;
                p.z += v.z * weight;
                sum += weight;
            }
            p = sum > 0 ? Vec3{p.x / sum, p.y / sum, p.z / sum} : rest_[i];
            if (!finite(p)) return false;
            moving = moving || !same(p, targets_[i]);
            targets_[i] = p;
        }
    }
    if (pose_changed) {
        palette_.assign(palette.begin(), palette.end());
        influences_ = influences;
        shape_changed_ = false;
    }
    const bool far = distance >= c.sleep_distance;
    const bool reset = last_ < 0 || time < last_ || far != distant_;
    const float dt = static_cast<float>(std::clamp(time - last_, 0.0, 1.0 / 15.0));
    // Past the longest step, on a jump or on more than about a sixth of a turn in one frame, the cloth goes along with its entity.
    const Vec3 way = moved.transform_point(targets_.front()), at = targets_.front();
    const scene::Mat4 still;
    const bool travels = !reset && dt > 0 && !std::equal(std::begin(moved.m), std::end(moved.m), std::begin(still.m)) &&
        moved.m[0] > 0.5f && moved.m[5] > 0.5f && moved.m[10] > 0.5f && std::hypot(way.x - at.x, way.y - at.y, way.z - at.z) * metres <= kClothJump;
    const float share = travels ? dt / static_cast<float>(time - last_) : 0;
    moving = moving || travels;
    last_ = time;
    distant_ = far;
    const bool active = moving || scene::dot(wind, wind) > 1e-6f;
    if (!reset && !moving && (dt == 0 || (sleeping_ && (far || !active)))) return true;
    if (reset || active) calm_ = 0;
    if (far) {
        points_ = targets_;
        (void)body_->step(targets_, {}, {}, {}, {}, 0, true, points_);
    } else {
        const float gust = 1 + c.gust * static_cast<float>(std::sin(2.3 * time) * std::cos(0.7 * time));
        const int steps = reset ? 1 : std::clamp(core::saturate_cast<int>(std::ceil(dt * 60 - 0.00001f)), 1, 4);
        const float h = reset ? 0 : dt / static_cast<float>(steps);
        const auto from = [&](int k) {
            const float w = share * (1 - static_cast<float>(k) / static_cast<float>(steps));
            scene::Mat4 m;
            for (int j = 0; j < 16; ++j) m.m[j] += (moved.m[j] - m.m[j]) * w;
            return m;
        };
        for (int i = 0; i < steps; ++i) {
            const float speed = body_->step(targets_, capsules, travels ? from(i + 1).inverse() * from(i) : still, {wind.x * gust, wind.y * gust, wind.z * gust}, gravity, h, distance >= c.lod_distance, points_, ground, metres);
            calm_ = !active && speed < 0.03f ? calm_ + h : 0;
        }
    }
    sleeping_ = far || calm_ >= 0.5f;
    for (std::size_t i = 0; i < points_.size(); ++i) {
        const auto p = points_[i];
        if (!finite(p)) return false;
        mesh_.positions[i] = {p.x, p.y, p.z};
    }
    body_->normals(normals_);
    rebuild(mesh_, normals_);
    ++revision_;
    return true;
}

bool probe_cloth() {
    assets::MeshPrimitive p;
    p.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};
    p.indices = {0, 1, 2, 1, 3, 2};
    ClothAsset c;
    c.pins = {1, 0, 1, 0};
    ClothSurface surface;
    if (!surface.bind(p, c)) return false;
    for (int i = 0; i <= 30; ++i)
        if (!surface.update(c, {}, {}, {0, 0, 4}, {0, -9.81f, 0}, i / 60.0, 1)) return false;
    core::set_probe_metric("cloth-vertices", p.positions.size());
    return surface.mesh().positions[0].z == 0 && surface.mesh().positions[1].z > 0.01f;
}
}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("cloth", "renderer", &jage::renderer::probe_cloth);
