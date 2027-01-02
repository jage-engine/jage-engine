#pragma once
#include <cmath>

#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/ui/world.hpp"

namespace jage::test {
namespace rn = renderer;
struct Street {
    rn::Renderer& renderer;
    ecs::World& world;
    std::uint64_t next = 9000000;
    std::uint64_t paint(float r, float g, float b) {
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = r; m.base_color[1] = g; m.base_color[2] = b;
        m.smoothness = 0.25f;
        const auto id = next++;
        renderer.bind_material(id, renderer.materials().add("sign/" + std::to_string(id), m, "Lit", false, false));
        return id;
    }
    void block(std::uint64_t material, schema::Vec3 p, schema::Vec3 size, float angle = 0, bool round = false) {
        const auto e = world.create<scene::Transform, rn::MeshRenderer>();
        auto& transform = *world.get<scene::Transform>(e);
        transform.position = p;
        transform.scale = size;
        transform.rotation = {0, 0, std::sin(angle / 2), std::cos(angle / 2)};
        auto& mesh = *world.get<rn::MeshRenderer>(e);
        mesh.mesh.id = round ? 8999998 : 8999999;
        mesh.material.id = material;
    }
    ecs::Entity sign() {
        renderer.bind_mesh(8999999, renderer.meshes().find("aa/cube"));
        renderer.bind_mesh(8999998, renderer.meshes().find("aa/sphere"));
        const auto lawn = paint(0.15f, 0.26f, 0.07f), river = paint(0.055f, 0.29f, 0.42f), wood = paint(0.19f, 0.095f, 0.04f);
        const std::uint64_t leaves[] = {paint(0.12f, 0.28f, 0.043f), paint(0.22f, 0.38f, 0.075f), paint(0.054f, 0.18f, 0.064f)};
        block(lawn, {3.8f, 0, -20}, {3.4f, 0.12f, 60});
        block(river, {12.5f, 0, -20}, {14, 0.05f, 60});
        block(lawn, {37, 0, -20}, {35, 0.15f, 60});
        for (int i = 0; i < 16; ++i) {
            const float z = -5.0f - static_cast<float>(i % 8) * 5.7f, x = i < 8 ? 4.65f : 20.25f;
            block(wood, {x, 1.65f, z}, {0.24f, 3.3f, 0.24f});
            for (int j = 0; j < 11; ++j) {
                const float f = static_cast<float>(i * 3 + j * 7);
                const float y = 3.55f + 0.68f * std::cos(f * 3);
                block(leaves[(i + j) % 3], {x + 0.94f * std::cos(f), y, z + 1.15f * std::sin(f)}, {2.65f, 2.71f, 2.87f}, 0, true);
            }
            if (i < 8) {
                block(wood, {2.22f, 0.51f, z}, {0.13f, 1.02f, 0.13f});
                block(wood, {2.22f, 0.51f, z - 2.85f}, {0.13f, 1.02f, 0.13f});
            }
        }
        for (float y : {0.42f, 0.92f}) block(wood, {2.22f, y, -26.375f}, {0.09f, 0.105f, 42.75f});
        for (int j = 0; j < 14; ++j)
            block(leaves[j % 3], {-1.0f + 4.0f * static_cast<float>(j), -0.5f, -48.0f}, {21, 13 + 6 * std::sin(static_cast<float>(j)), 12}, 0, true);
        const auto stone = paint(0.52f, 0.39f, 0.27f), mortar = paint(0.27f, 0.20f, 0.15f), sand = paint(0.63f, 0.51f, 0.38f);
        const auto brass = paint(0.95f, 0.63f, 0.19f), enamel = paint(0.014f, 0.075f, 0.077f), edge = paint(0.015f, 0.022f, 0.027f);
        block(mortar, {-3.4f, 1.08f, -2.91f}, {4.78f, 2.16f, 0.26f});
        for (int j = 0; j < 12; ++j) for (int i = 0; i < 9; ++i) {
            const float wide = i == 0 && (j % 2) != 0 ? 0.30f : 0.60f;
            const float at = -1.0f - 0.60f * static_cast<float>(i) + ((j % 2) != 0 && i != 0 ? 0.30f : 0.0f);
            block((i + j * 3) % 7 == 0 ? sand : stone, {at - wide / 2, 0.09f + 0.18f * static_cast<float>(j), -2.90f}, {wide - 0.01f, 0.172f, 0.28f});
        }
        block(sand, {-3.5f, 2.21f, -2.90f}, {5.10f, 0.1f, 0.39f});
        block(edge, {-2.25f, 1.54f, -2.715f}, {2.15f, 0.65f, 0.10f});
        block(brass, {-2.25f, 1.54f, -2.66f}, {2.09f, 0.59f, 0.014f});
        block(enamel, {-2.25f, 1.54f, -2.65f}, {2.06f, 0.56f, 0.012f});
        for (float dx : {-0.97f, 0.97f}) for (float dy : {-0.22f, 0.22f})
            block(brass, {-2.25f + dx, 1.54f + dy, -2.64f}, {0.016f, 0.016f, 0.012f}, 0.785f);
        block(brass, {-1.53f, 1.54f, -2.64f}, {0.27f, 0.034f, 0.012f});
        for (float side : {-1.0f, 1.0f})
            block(brass, {-1.435f, 1.54f + 0.05f * side, -2.64f}, {0.15f, 0.034f, 0.012f}, -side * 0.785f);
        const auto e = world.create<scene::Transform, ui::WorldText>();
        world.get<scene::Transform>(e)->position = {-2.46f, 1.54f, -2.639f};
        auto& text = *world.get<ui::WorldText>(e);
        text.text = schema::intern("River Walk");
        text.size = 0.26f;
        text.color = {1, 0.96f, 0.83f, 1};
        text.lighting = ui::WorldLighting::Lit;
        return e;
    }
};

inline void pedestrian(Street& street, const char* name, float x, float z, float yaw, schema::Vec3 coat, schema::Vec3 skin, int hat) {
    const auto cloth = street.paint(coat.x, coat.y, coat.z), face = street.paint(skin.x, skin.y, skin.z);
    const auto dark = street.paint(0.014f, 0.021f, 0.029f), trousers = street.paint(0.045f, 0.083f, 0.132f);
    const auto trim = street.paint(0.80f, 0.56f, 0.23f), hair = street.paint(0.063f, 0.030f, 0.019f);
    const auto white = street.paint(0.84f, 0.81f, 0.69f);
    const auto part = [&](std::uint64_t material, float dx, float y, float dz, float w, float h, float d) {
        const auto e = street.world.create<scene::Transform, rn::MeshRenderer>();
        auto& t = *street.world.get<scene::Transform>(e);
        t.position = {x + dx * std::cos(yaw) + dz * std::sin(yaw), y, z + dz * std::cos(yaw) - dx * std::sin(yaw)};
        t.rotation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
        t.scale = {w, h, d};
        auto& mesh = *street.world.get<rn::MeshRenderer>(e);
        mesh.mesh.id = 8999999;
        mesh.material.id = material;
    };
    for (float side : {-1.0f, 1.0f}) {
        const float foot = side * 0.045f;
        part(dark, side * 0.106f, 0.068f, foot + 0.04f, 0.178f, 0.136f, 0.28f);
        part(white, side * 0.106f, 0.014f, foot + 0.04f, 0.180f, 0.028f, 0.282f);
        part(trousers, side * 0.106f, 0.487f, foot, 0.17f, 0.74f, 0.184f);
        part(cloth, side * 0.279f, 1.116f, -foot, 0.144f, 0.527f, 0.19f);
        part(trim, side * 0.279f, 0.893f, -foot, 0.146f, 0.043f, 0.192f);
        part(face, side * 0.279f, 0.796f, -foot, 0.122f, 0.148f, 0.139f);
    }
    part(cloth, 0, 1.092f, 0, 0.418f, 0.61f, 0.296f);
    part(dark, 0, 1.068f, 0.15f, 0.016f, 0.56f, 0.01f);
    part(trim, 0, 1.375f, 0, 0.427f, 0.09f, 0.318f);
    part(trim, -0.106f, 1.22f, 0.15f, 0.078f, 0.036f, 0.014f);
    part(face, 0, 1.602f, 0, 0.358f, 0.374f, 0.313f);
    part(hair, 0, 1.768f, -0.005f, 0.389f, 0.12f, 0.352f);
    part(hair, 0, 1.63f, -0.142f, 0.38f, 0.246f, 0.075f);
    part(hair, -0.148f, 1.682f, 0.143f, 0.075f, 0.117f, 0.046f);
    part(hair, 0.156f, 1.689f, 0.138f, 0.055f, 0.104f, 0.052f);
    for (float side : {-1.0f, 1.0f}) {
        part(dark, side * 0.086f, 1.599f, 0.16f, 0.031f, 0.053f, 0.012f);
        part(white, side * 0.086f, 1.611f, 0.167f, 0.01f, 0.012f, 0.004f);
    }
    part(hair, 0, 1.499f, 0.158f, 0.068f, 0.012f, 0.008f);
    if (hat == 1) {
        part(cloth, 0, 1.831f, 0, 0.399f, 0.115f, 0.353f);
        part(dark, 0, 1.771f, 0.099f, 0.407f, 0.036f, 0.415f);
    } else if (hat == 2) {
        part(trim, 0, 1.80f, 0, 0.412f, 0.101f, 0.363f);
        part(cloth, 0, 1.862f, 0, 0.361f, 0.119f, 0.33f);
    }
    const auto e = street.world.create<scene::Transform, ui::WorldLabel>();
    street.world.get<scene::Transform>(e)->position = {x, 0, z};
    auto& label = *street.world.get<ui::WorldLabel>(e);
    label.offset = {0, 1.95f, 0};
    label.gap = 9;
    label.text = schema::intern(name);
    label.moves = 3;
}

}  // namespace jage::test
