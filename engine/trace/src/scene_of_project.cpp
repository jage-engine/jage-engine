// A project's scene for the processor's rays: the far-building bake's readers, one tree a mesh, and what a material lets through.
// source: own, manual 62 "Holes and glass"
#include "jage/trace/scene_of_project.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/csg/csg.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"

namespace jage::trace {

struct ProjectScene::Mesh {
    std::uint64_t id = 0;
    std::vector<assets::MeshPrimitive> primitives;
    std::vector<std::shared_ptr<TriangleTree>> trees;  // by primitive
};

struct ProjectScene::Surface {
    std::uint64_t material = 0;
    bool clip = false, glass = false;
    renderer::RenderFace face = renderer::RenderFace::Front;
    renderer::BlendMode blend = renderer::BlendMode::Alpha;
    std::array<float, 4> color{1, 1, 1, 1};
    std::array<float, 4> scale_offset{1, 1, 0, 0};
    float cutoff = 0.5f;
    bool gradient = false;
    std::array<float, 3> gradient_of{1, 1, 1};  // alpha at v 0, at v 1, and the factor on both
    assets::Image map;                          // RGBA8 rows; empty: white

    [[nodiscard]] std::array<float, 4> texel(double u, double v) const {
        if (map.pixels.empty()) return {1, 1, 1, 1};
        const auto at = [](double x, std::uint32_t n) {
            const double f = (x - std::floor(x)) * static_cast<double>(n);
            return static_cast<std::size_t>(std::min(static_cast<double>(n - 1), std::max(0.0, f)));
        };
        const std::uint8_t* p = map.pixels.data() + (at(v, map.height) * map.width + at(u, map.width)) * 4;
        return {static_cast<float>(p[0]) / 255.0f, static_cast<float>(p[1]) / 255.0f, static_cast<float>(p[2]) / 255.0f, static_cast<float>(p[3]) / 255.0f};
    }
    // What the picture behind the surface is multiplied by where it is drawn.
    [[nodiscard]] Light through(double u, double v, bool front) const {
        const auto st = [](float x) { return static_cast<double>(x); };
        const std::array<float, 4> t = texel(u * st(scale_offset[0]) + st(scale_offset[2]), v * st(scale_offset[1]) + st(scale_offset[3]));
        float alpha = t[3] * color[3];
        if (gradient) alpha *= std::clamp((gradient_of[0] + (gradient_of[1] - gradient_of[0]) * static_cast<float>(v)) * gradient_of[2], 0.0f, 1.0f);
        if (clip && alpha < cutoff) return {1, 1, 1};
        if (!glass) return {0, 0, 0};
        // glass draws its shown side alone, so a pane with two faces counts once and a single sheet counts from both sides of a two-sided one
        if (face != renderer::RenderFace::Both && front != (face == renderer::RenderFace::Front)) return {1, 1, 1};
        if (blend == renderer::BlendMode::Additive) return {1, 1, 1};
        if (blend == renderer::BlendMode::Multiply) {
            Light out{};
            for (std::size_t c = 0; c < 3; ++c) out[c] = std::clamp(assets::srgb_to_linear(t[c]) * color[c], 0.0f, 1.0f);
            return out;
        }
        const float left = std::clamp(1.0f - alpha, 0.0f, 1.0f);
        return {left, left, left};
    }
};

ProjectScene::ProjectScene() = default;
ProjectScene::~ProjectScene() = default;

ProjectScene::Mesh* ProjectScene::mesh(assets::Database& db, std::uint64_t id, std::string& error) {
    for (const auto& m : meshes_) if (m->id == id) return m.get();
    auto next = std::make_unique<Mesh>();
    next->id = id;
    core::Sha256 hash;
    if (!assets::load_model_primitives(db, assets::AssetId{id}, next->primitives, hash, error, assets::AssetRequester::engine("trace", "light scene"))) return nullptr;
    for (std::size_t i = 0; i < next->primitives.size(); ++i) next->trees.push_back(std::make_shared<TriangleTree>());
    return meshes_.emplace_back(std::move(next)).get();
}

void ProjectScene::build() {
    jobs::Counter done;
    for (const auto& m : meshes_)
        for (std::size_t i = 0; i < m->primitives.size(); ++i) {
            jobs::JobDesc job;
            job.name = "trace.mesh";
            job.subsystem = "trace";
            job.signal = &done;
            job.fn = [&p = m->primitives[i], &tree = *m->trees[i]] {
                tree.reserve(p.indices.size() / 3);
                for (std::size_t k = 0; k + 2 < p.indices.size(); k += 3) {
                    Corners t{};
                    // a triangle that names no vertex keeps its number and stops nothing
                    if (p.indices[k] < p.positions.size() && p.indices[k + 1] < p.positions.size() && p.indices[k + 2] < p.positions.size())
                        for (std::size_t c = 0; c < 3; ++c) { const assets::Vec3& v = p.positions[p.indices[k + c]]; t[c] = {v.x, v.y, v.z}; }
                    tree.add(t);
                }
                tree.build();
            };
            jobs::run(std::move(job));
        }
    jobs::wait(done);
    scene_.build([this](const Crossing& at) {
        const Part& part = parts_[at.item];
        const assets::MeshPrimitive& p = part.mesh->primitives[part.primitive];
        double u = 0, v = 0;
        if (p.uv0.size() == p.positions.size()) {
            const std::size_t k = static_cast<std::size_t>(at.triangle) * 3;
            const std::array<double, 3> share{1 - at.u - at.v, at.u, at.v};
            for (std::size_t c = 0; c < 3; ++c) { const assets::Vec2& t = p.uv0[p.indices[k + c]]; u += share[c] * static_cast<double>(t.x); v += share[c] * static_cast<double>(t.y); }
        }
        return part.surface->through(u, v, at.front);
    });
}

bool ProjectScene::read(assets::Database& db, const scene::Document& expanded, bool all, std::string& error) {
    const schema::Type* type = schema::find_type("MeshRenderer");
    if (type == nullptr) { error = "the MeshRenderer component is not registered"; return false; }
    std::vector<std::shared_ptr<const assets::Model>> held;
    const renderer::MaterialTextureLoader load = renderer::bake_texture_loader(db);
    const SurfaceOf surface_of = [&](std::uint64_t id, std::string& why) -> const Surface* {
        for (const auto& s : surfaces_) if (s->material == id) return s.get();
        auto s = std::make_unique<Surface>();
        s->material = id;
        renderer::MaterialAsset m;
        std::string text;
        bool graph = false;
        if (!renderer::read_bake_material(db, id, m, text, held, nullptr, why, &graph)) return nullptr;
        if (graph) reading_.issues.push_back("material " + assets::AssetId{id}.str() + " is a shader graph: its surface counts as solid");
        else if (m.family() == renderer::MaterialFamily::Surface) {
            const renderer::SurfaceMaterialProperties& p = m.surface;
            s->clip = p.alpha_clip;
            s->glass = m.transparent();
            s->face = p.cull;
            s->blend = p.blend;
            s->color = {p.base_color.r, p.base_color.g, p.base_color.b, p.base_color.a};
            s->scale_offset = {p.base_map_st.x, p.base_map_st.y, p.base_map_st.z, p.base_map_st.w};
            s->cutoff = p.cutoff;
            s->gradient = p.alpha_gradient;
            s->gradient_of = {p.alpha_at_v0, p.alpha_at_v1, p.alpha_gradient_scale};
            if (const auto it = m.textures.find("_BaseMap"); (s->clip || s->glass) && it != m.textures.end() && !it->second.empty()) {
                assets::Image image;
                if (!load(it->second, image) || !assets::to_rgba8(std::move(image), s->map, why)) { why = "the base map " + it->second + " did not load"; return nullptr; }
            }
        } else if (m.transparent()) {
            s->glass = true;
            s->color = {1, 1, 1, 0};
            reading_.issues.push_back("material " + assets::AssetId{id}.str() + " (" + m.shader + "): lets all light through");
        }
        return surfaces_.emplace_back(std::move(s)).get();
    };
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        const auto it = e->components.find("MeshRenderer");
        if (it == e->components.end() || !scene::enabled_in_hierarchy(expanded, id)) continue;
        renderer::MeshRenderer mr;
        std::vector<schema::Issue> issues;
        if (!schema::from_json(*type, it->second, &mr, issues, scene::scene_ref_codec())) { error = e->name + ": the MeshRenderer does not read"; return false; }
        if (mr.mesh.id == 0 || mr.shadow_casting_mode == renderer::ShadowCastingMode::Off || mr.weather_cover == renderer::WeatherCover::Only) continue;
        if (const auto lod = e->components.find("LodMember"); lod != e->components.end())
            if (const core::json::Value* level = lod->second.find("level"); level != nullptr && level->is_number() && level->as_double() > 0) continue;
        if (!mr.is_static && !all) { ++reading_.moving; continue; }
        std::string why;
        const Mesh* m = mesh(db, mr.mesh.id, why);
        if (m == nullptr) { error = e->name + ": " + why; return false; }
        const scene::Mat4 world = scene::document_world_matrix(expanded, id);
        const Placed place(world.m);
        ++reading_.objects;
        for (std::size_t i = 0; i < m->primitives.size(); ++i) {
            const std::uint64_t material = renderer::material_of(mr, i);
            if (i > 0 && material == 0) continue;
            const Surface* s = surface_of(material, why);
            if (s == nullptr) { error = e->name + ": " + why; return false; }
            (void)scene_.add(m->trees[i], place, s->clip || s->glass);
            parts_.push_back({m, i, s});
            ++reading_.parts;
            reading_.cutouts += s->clip ? 1u : 0u;
            reading_.glass += s->glass ? 1u : 0u;
        }
    }
    if (!read_bodies(db, expanded, surface_of, error)) return false;
    build();
    return true;
}

// The bodies and combined shapes of the scene, worked out as the player does and drawn by nobody.
bool ProjectScene::read_bodies(assets::Database& db, const scene::Document& expanded, const SurfaceOf& surface_of, std::string& error) {
    std::set<std::uint64_t> bound;
    if (!physics::bind_document_meshes(db, expanded, bound, reading_.issues)) { error = "a mesh that a body is made of did not load"; return false; }
    ecs::World world;
    (void)scene::instantiate(expanded, world);
    csg::update(world, true);
    (void)csg::update_combines(world, true);
    bool ok = true;
    for (const auto& [entity, body] : csg::render_meshes(world)) {
        if (!ok || !world.alive(entity) || body.mesh == nullptr) continue;
        Mesh& m = *meshes_.emplace_back(std::make_unique<Mesh>());
        const scene::Mat4 at = scene::world_matrix(world, entity);
        const Placed place(at.m);
        ++reading_.objects;
        for (std::size_t i = 0; i < body.mesh->submeshes.size() && ok; ++i) {
            assets::MeshPrimitive& p = m.primitives.emplace_back();
            for (const csg::Vec3& v : body.mesh->positions) p.positions.push_back({v.x, v.y, v.z});
            for (const csg::Vec2& v : body.mesh->uv0) p.uv0.push_back({v.x, v.y});
            p.indices = body.mesh->submeshes[i];
            m.trees.push_back(std::make_shared<TriangleTree>());
            const std::size_t slot = body.materials.empty() ? 0 : std::min<std::size_t>(body.mesh->materials[i], body.materials.size() - 1);
            std::string why;
            const Surface* s = surface_of(body.materials.empty() ? 0 : body.materials[slot], why);
            if (s == nullptr) { error = why; ok = false; break; }
            (void)scene_.add(m.trees[i], place, s->clip || s->glass);
            parts_.push_back({&m, i, s});
            ++reading_.parts;
            reading_.cutouts += s->clip ? 1u : 0u;
            reading_.glass += s->glass ? 1u : 0u;
        }
    }
    csg::release(world);
    return ok;
}

bool ProjectScene::read_copies(assets::Database& db, assets::AssetId model, std::uint32_t count, std::string& error) {
    const Mesh* m = mesh(db, model.value, error);
    if (m == nullptr) return false;
    const Surface* s = surfaces_.emplace_back(std::make_unique<Surface>()).get();
    float wide = 0;
    for (const assets::MeshPrimitive& p : m->primitives) for (const assets::Vec3& v : p.positions) wide = std::max({wide, std::fabs(v.x), std::fabs(v.z)});
    std::uint32_t side = 1;
    while (static_cast<std::uint64_t>(side) * side < count) ++side;
    for (std::uint32_t k = 0; k < count; ++k) {
        const float step = 2 * wide + 1;
        const std::array<float, 16> at{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, static_cast<float>(k % side) * step, 0, static_cast<float>(k / side) * step, 1};
        ++reading_.objects;
        for (std::size_t i = 0; i < m->primitives.size(); ++i) { (void)scene_.add(m->trees[i], Placed(at.data())); parts_.push_back({m, i, s}); ++reading_.parts; }
    }
    build();
    return true;
}

}  // namespace jage::trace
