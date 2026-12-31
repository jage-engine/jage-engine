#include <algorithm>
#include <cmath>

#include "project_view.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"

namespace jage::vegetation::scene_detail {
namespace rn = renderer;

schema::Vec3 unit(const schema::Vec3& v) { const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); return {v.x / l, v.y / l, v.z / l}; }
schema::Vec3 cross(const schema::Vec3& a, const schema::Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
schema::Quat look(const schema::Vec3& forward, const schema::Vec3& up) {
    const schema::Vec3 z = unit({-forward.x, -forward.y, -forward.z});
    const schema::Vec3 x = unit(cross(up, z)), y = cross(z, x);
    const float m00 = x.x, m11 = y.y, m22 = z.z, trace = m00 + m11 + m22;
    if (trace > 0) { const float s = std::sqrt(trace + 1.0f) * 2.0f; return {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s}; }
    if (m00 > m11 && m00 > m22) { const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f; return {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s}; }
    if (m11 > m22) { const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f; return {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s}; }
    const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
    return {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
}

void stage_view(Stage& s, float fov, float far_plane, std::uint32_t msaa) {
    s.camera = s.world.create<jage::scene::Transform, rn::Camera>();
    rn::Camera* c = s.world.get<rn::Camera>(s.camera);
    c->fov = fov; c->near_plane = 0.1f; c->far_plane = far_plane; c->msaa = msaa; c->main = true;
    c->clear_flags = rn::CameraClearFlags::SolidColor;
    c->clear_color = {1, 0, 1, 1};
    s.sun = s.world.create<jage::scene::Transform, rn::Light>();
    rn::Light* l = s.world.get<rn::Light>(s.sun);
    l->kind = rn::LightKind::Directional;
    l->color = {1.0f, 0.96f, 0.9f, 1};
    rn::set_reference_intensity(*l, 1.3f);
    l->shadows = true;
    s.world.get<jage::scene::Transform>(s.sun)->rotation = look(unit({-0.45f, -0.75f, -0.48f}), {0, 1, 0});
}

void aim(Stage& s, const schema::Vec3& eye, const schema::Vec3& target) {
    jage::scene::Transform* t = s.world.get<jage::scene::Transform>(s.camera);
    t->position = eye;
    t->rotation = look(unit({target.x - eye.x, target.y - eye.y, target.z - eye.z}), {0, 1, 0});
}

rn::RenderSettings check_settings(std::uint32_t width, std::uint32_t height) {
    rn::RenderSettings s;
    s.width = width; s.height = height;
    s.mesh_lod_threshold = static_cast<float>(height) / 1080.0f;  // the levels of a 1080-line view
    s.msaa = 1;
    s.post = false;
    s.shadow_distance = 120;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    return s;
}

bool open_project(const std::string& folder, const std::string& world, std::string_view layers, ProjectScene& ps, std::string& error) {
    if (!ps.project.open(folder, error) || !ps.tiles.open(ps.project, world, error) || !open_world(ps.project, world, ps.world, error)) return false;
    if (!ps.world.table_present) { error = "world " + world + " names no vegetation table"; return false; }
    if (!terrain::project_material(ps.project, static_cast<std::uint32_t>(ps.tiles.terrain().layers.size()), layers, 512, ps.material, error)) return false;
    const jage::scene::WorldGrid& g = ps.tiles.grid();
    ps.eye = {static_cast<float>(g.origin_x + g.cell * (g.count_x / 2 + 0.5)), 30, static_cast<float>(g.origin_z + g.cell * (g.count_z / 2 + 0.5))};
    ps.db = std::make_unique<assets::Database>(ps.project.resolved_root());
    if (!ps.db->open()) { error = "the project's asset database does not open"; return false; }
    ps.db->ensure_indexed();
    return true;
}

bool draw_project(rn::Renderer& r, ProjectScene& ps, const schema::Vec3& eye, const schema::Vec3& target, const Table& table, const BakeSources* sources, std::string& error) {
    const jage::scene::WorldGrid& g = ps.tiles.grid();
    ps.cells.reset();
    ps.terrain = terrain::TerrainRenderer::create(r, ps.tiles.terrain(), g, kSlots, ps.material, error);
    if (ps.terrain == nullptr) return false;
    const auto cx = static_cast<std::int64_t>((static_cast<double>(eye.x) - g.origin_x) / g.cell), cz = static_cast<std::int64_t>((static_cast<double>(eye.z) - g.origin_z) / g.cell);
    BakeSources src;
    if (sources != nullptr) src = *sources;
    else if (!project_bake_sources(r, *ps.db, table, src, error)) return false;
    ps.cells = VegetationRenderer::create(r, *ps.terrain, g, table, src, error);
    if (ps.cells == nullptr) return false;
    for (std::int64_t z = cz - 1; z <= cz + 1; ++z)
        for (std::int64_t x = cx - 1; x <= cx + 1; ++x) {
            if (x < 0 || z < 0 || x >= g.count_x || z >= g.count_z) continue;
            const auto ux = static_cast<std::uint32_t>(x), uz = static_cast<std::uint32_t>(z);
            terrain::RenderTile t;
            if (!ps.tiles.bake(ux, uz, t, error) || !ps.terrain->add(std::move(t), error)) return false;
            std::vector<std::uint32_t> words;
            bool present = false;
            if (!read_chunk(ps.project, ps.world, ux, uz, words, present, error)) return false;
            if (present && !ps.cells->admit(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z), deflate_cells(words), error)) return false;
        }
    if (!ps.staged) stage_view(ps.stage, 50.0f, 1000.0f);
    ps.staged = true;
    aim(ps.stage, eye, target);
    return true;
}

}  // namespace jage::vegetation::scene_detail
