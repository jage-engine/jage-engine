#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"

// The engine's own test graphs (engine/shadergraph/tests/fixtures/graphs): panel (lit), flash (additive, reads the depth copy), glass (reads both copies).
namespace jage::renderer::test {

inline std::string graph_fixture(std::string_view name) { return platform::join(JAGE_GRAPH_FIXTURES, std::string(name) + ".shadergraph.json"); }

// a fixture graph's material with its defaults; `issues` names what did not load
inline std::uint32_t add_graph_fixture(Renderer& renderer, std::string_view key, std::string_view name, std::vector<std::string>& issues) {
    shadergraph::Graph graph;
    std::string error;
    if (!shadergraph::load_graph(graph_fixture(name), graph, error)) { issues.push_back(error); return renderer.materials().default_material(); }
    const core::json::Value material = shadergraph::default_material(graph, std::string(name) + ".shadergraph.json", name);
    const MaterialTextureLoader none = [](const std::string&, assets::Image&) { return false; };
    return load_graph_material(renderer.materials(), renderer.textures(), key, material, JAGE_GRAPH_FIXTURES, none, issues);
}

// a panel sphere over a panel floor under a shadowing sun, a flash quad in front of them
inline bool build_graph_scene(Renderer& renderer, ecs::World& world, ecs::Entity& camera, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    std::vector<std::string> issues;
    const std::uint32_t panel = add_graph_fixture(renderer, "graph-scene/panel", "panel", issues), flash = add_graph_fixture(renderer, "graph-scene/flash", "flash", issues);
    if (!issues.empty()) { error = issues.front(); return false; }
    const ecs::TypeId drawn[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    std::uint64_t id = 0x6a900;
    const auto add = [&](std::uint32_t mesh, std::uint32_t material, const schema::Vec3& at, const schema::Quat& turned) {
        const ecs::Entity e = world.create(drawn);
        world.get<scene::Transform>(e)->position = at;
        world.get<scene::Transform>(e)->rotation = turned;
        MeshRenderer* m = world.get<MeshRenderer>(e);
        m->mesh.id = id++;
        m->material.id = id++;
        renderer.bind_mesh(m->mesh.id, mesh);
        renderer.bind_material(m->material.id, material);
    };
    add(renderer.meshes().add_primitive("graph-scene/floor", make_plane(12, 1)), panel, {0, -1, 0}, {});
    add(renderer.meshes().add_primitive("graph-scene/sphere", make_sphere(1, 32, 16)), panel, {0, 0, 0}, {});
    add(renderer.meshes().add_primitive("graph-scene/flash", make_plane(1.5f, 1)), flash, {1.2f, 0, 1}, quat_from_euler_degrees(90, 0, 0));
    const ecs::TypeId lit[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
    const ecs::Entity sun = world.create(lit);
    world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-50, 30, 0);
    Light* l = world.get<Light>(sun);
    l->kind = LightKind::Directional;
    set_reference_intensity(*l, 1);
    l->shadows = true;
    const ecs::TypeId seen[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    camera = world.create(seen);
    world.get<scene::Transform>(camera)->position = {0, 1, 5};
    world.get<scene::Transform>(camera)->rotation = quat_from_euler_degrees(-10, 0, 0);
    world.advance_tick();
    return true;
}

}  // namespace jage::renderer::test
