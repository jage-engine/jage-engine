#pragma once
#include "jage/renderer/math.hpp"
#include "jage/roads/rail_mesh.hpp"
#include "jage/roads/street_render.hpp"
#include "jage/scene/transform.hpp"

namespace jage::roads {

// source: own, manual 60 "Drawing a railway"
struct RailDraws {
    std::vector<ecs::Entity> entities;
    std::vector<std::uint64_t> meshes;

    void release(renderer::Renderer& renderer, ecs::World& world) {
        for (auto e : entities) if (world.alive(e)) world.destroy(e);
        for (auto id : meshes) renderer.destroy_mesh(id);
        entities.clear();
        meshes.clear();
    }
};

inline schema::Vec3 rail_position(RailPoint point) {
    return {static_cast<float>(point.x),static_cast<float>(point.y),static_cast<float>(point.z)};
}

inline schema::Quat rail_rotation(const RailFrame& frame) {
    renderer::Mat4 matrix;
    int column = 0;
    for (auto axis : {frame.left,frame.up,frame.forward}) {
        const auto v = rail_position(axis);
        matrix.at(0,column) = v.x;
        matrix.at(1,column) = v.y;
        matrix.at(2,column++) = v.z;
    }
    return renderer::rotation_of(matrix);
}

struct RailTile {
    std::vector<assets::Image> base, normal, mask;
};
[[nodiscard]] RailTile rail_ballast(std::uint32_t seed = 1346789);

[[nodiscard]] std::vector<assets::Image> rail_sleeper_tile(bool wooden, std::uint32_t seed = 7463);
struct RailUpload {
    struct Batch {
        std::size_t material;
        renderer::DynamicMesh mesh;
    };
    struct Tie {
        schema::Vec3 position;
        schema::Quat rotation;
        float width;
        bool wooden;
    };
    std::vector<Batch> batches;
    std::vector<Tie> sleepers;
    RailPoint origin;

    bool prepare(const RailChunk& chunk) {
        origin = chunk.origin;
        batches.reserve(chunk.batches.size());
        for (std::size_t i = 0; i < chunk.batches.size(); ++i) {
            const auto& batch = chunk.batches[i];
            if (batch.indices.empty()) continue;
            auto& dst = batches.emplace_back();
            dst.material = i;
            if (!street_mesh(batch,dst.mesh) ||
                (i == static_cast<unsigned>(RailMaterial::ballast) && !dst.mesh.recalculate_tangents())) return false;
        }
        sleepers.reserve(chunk.sleepers.size());
        for (const auto& tie : chunk.sleepers)
            sleepers.push_back({rail_position(tie.frame.centre),rail_rotation(tie.frame),static_cast<float>(tie.width),tie.wooden});
        return true;
    }
};

struct RailSurfaces {
    renderer::DynamicMesh cast, wood;
    bool ready = street_mesh(rail_sleeper(),cast) && street_mesh(rail_sleeper(true),wood);
    RailTile ballast = rail_ballast();
    std::vector<assets::Image> concrete = rail_sleeper_tile(false), timber = rail_sleeper_tile(true);
    std::vector<assets::Image> asphalt = street_tile(StreetMaterial::asphalt), iron = street_tile(StreetMaterial::iron);
};

inline RailChunk rail_street(const Street& surface) {
    RailChunk street;
    using Point = std::array<float,3>;
    std::map<std::pair<Point,Point>,unsigned> edges;
    street.origin = {static_cast<double>(surface.origin_x),static_cast<double>(surface.origin_y),static_cast<double>(surface.origin_z)};
    for (std::size_t i = 0; i < surface.batches.size(); ++i) {
        const auto& batch = surface.batches[i];
        const auto material = static_cast<StreetMaterial>(i);
        const auto kind = material == StreetMaterial::iron ? RailMaterial::iron : RailMaterial::road;
        auto& all = street.batches[static_cast<std::size_t>(kind)];
        const auto offset = static_cast<std::uint32_t>(all.vertices.size());
        all.vertices.insert(all.vertices.end(),batch.vertices.begin(),batch.vertices.end());
        for (auto index : batch.indices) all.indices.push_back(index+offset);
        const auto point = [&](std::size_t k) {
            const auto& v = batch.vertices[batch.indices[k]];
            return Point{v.x,v.y,v.z};
        };
        for (std::size_t k = 0; k < batch.indices.size(); k += 3) {
            for (std::size_t j = 0; j < 3; ++j) {
                const auto a = point(k+j), b = point(k+(j+1)%3);
                if (a != b) ++edges[std::minmax(a,b)];
            }
        }
    }
    auto& apron = street.batches[static_cast<std::size_t>(RailMaterial::concrete)];
    for (const auto& [edge,count] : edges) {
        if (count != 1) continue;
        const auto& [a,b] = edge;
        if (a[0] == b[0] && a[2] == b[2]) continue;
        const auto first = static_cast<std::uint32_t>(apron.vertices.size());
        for (auto p : {a,b}) {
            for (float drop : {0.f,0.64f})
                apron.vertices.push_back({p[0],p[1]-drop,p[2],p[0]+p[2],drop,{},0xff202325});
        }
        apron.indices.insert(apron.indices.end(),{first,first+1,first+2,first+2,first+1,first+3});
    }
    return street;
}

struct RailMaterials {
    std::uint64_t first = 0, sleeper = 0, timber = 0;

    bool bind(renderer::Renderer& renderer, std::uint64_t base, RailSurfaces&& tiles) {
        if (!tiles.ready) return false;
        const auto& ballast = tiles.ballast;
        first = base;
        for (unsigned i = 0; i < static_cast<unsigned>(RailMaterial::count); ++i) {
            const auto kind = static_cast<RailMaterial>(i);
            const auto name = "rail/"+std::to_string(i);
            renderer::GpuMaterial m;
            m.flags = renderer::kVertexTint | renderer::kDoubleSided;
            m.metallic = kind == RailMaterial::metal ? 0.63f : 0;
            m.smoothness = kind == RailMaterial::metal ? 0.47f : kind == RailMaterial::glass ? 0.85f : 0.18f;
            if (kind == RailMaterial::ballast) {
                m.base_map = renderer.textures().add_mips(name,ballast.base);
                m.bump_map = renderer.textures().add_mips(name+"/normal",ballast.normal);
                m.flags = renderer::kVertexTint | renderer::kSimpleLit | renderer::kSmoothnessAlbedoAlpha;
                m.specular_color[0] = m.specular_color[1] = m.specular_color[2] = 0.036f;
                m.smoothness = 1;
            } else if (kind == RailMaterial::concrete) m.base_map = renderer.textures().add_mips(name,tiles.concrete);
            else if (kind == RailMaterial::timber) m.base_map = renderer.textures().add_mips(name,tiles.timber);
            else if (kind == RailMaterial::iron) m = street_material(StreetMaterial::iron,renderer.textures().add_mips(name,tiles.iron),false);
            else if (kind == RailMaterial::road) m = street_material(StreetMaterial::asphalt,renderer.textures().add_mips(name,tiles.asphalt),false);
            renderer.bind_material(first+i,renderer.materials().add(name,m,"lit.slang",false,false));
        }
        timber = renderer.create_mesh("rail/timber");
        sleeper = renderer.create_mesh("rail/sleeper");
        auto* cast = renderer.dynamic_mesh(sleeper);
        auto* wood = renderer.dynamic_mesh(timber);
        if (!cast || !wood) return false;
        *cast = std::move(tiles.cast);
        *wood = std::move(tiles.wood);
        return true;
    }

    bool upload(renderer::Renderer& renderer, ecs::World& world, const RailChunk& chunk, RailDraws& out) const {
        RailUpload data;
        return data.prepare(chunk) && upload(renderer,world,std::move(data),out);
    }

    bool upload(renderer::Renderer& renderer, ecs::World& world, RailUpload&& chunk, RailDraws& out) const {
        RailDraws next;
        next.entities.reserve(chunk.batches.size()+chunk.sleepers.size());
        next.meshes.reserve(chunk.batches.size());
        const auto instance = [&](std::uint64_t id, std::uint64_t material, schema::Vec3 position) {
            const auto entity = world.create<scene::Transform,renderer::MeshRenderer>();
            next.entities.push_back(entity);
            auto* mr = world.get<renderer::MeshRenderer>(entity);
            mr->mesh.id = id;
            mr->material.id = material;
            auto* transform = world.get<scene::Transform>(entity);
            transform->position = position;
            return transform;
        };
        for (auto& batch : chunk.batches) {
            const auto id = renderer.create_mesh("rail/batch");
            next.meshes.push_back(id);
            auto* mesh = renderer.dynamic_mesh(id);
            if (!mesh) {
                next.release(renderer,world);
                return false;
            }
            *mesh = std::move(batch.mesh);
            instance(id,first+batch.material,rail_position(chunk.origin));
        }
        for (const auto& tie : chunk.sleepers) {
            const auto kind = tie.wooden ? RailMaterial::timber : RailMaterial::concrete;
            auto* tr = instance(tie.wooden ? timber : sleeper,first+static_cast<unsigned>(kind),tie.position);
            tr->rotation = tie.rotation;
            tr->scale = {static_cast<float>(tie.width),1,1};
        }
        out.release(renderer,world);
        out = std::move(next);
        return true;
    }
};
}  // namespace jage::roads
