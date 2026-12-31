#pragma once
#include "jage/renderer/contact_shadows.hpp"

namespace jage::renderer {
// Acceptance scenes for contact shadows (tests, `jage contact-shadows`, `JAGE_TEST_SCENE_PROBE`).
enum class ContactShadowSceneKind : std::uint8_t { Contact, ThinFin, LocalLights };
[[nodiscard]] bool parse_contact_shadow_scene_kind(std::string_view name, ContactShadowSceneKind& out) noexcept;
[[nodiscard]] std::string_view contact_shadow_scene_kind_name(ContactShadowSceneKind kind) noexcept;

struct ContactShadowScene {
    ContactShadowSceneKind kind = ContactShadowSceneKind::Contact;
    ecs::Entity camera, environment, sun, caster;
    std::vector<ecs::Entity> local_lights;
    schema::Vec3 eye{}, target{};
};

[[nodiscard]] bool build_contact_shadow_scene(Renderer& renderer, ecs::World& world, ContactShadowSceneKind kind, ContactShadowScene& out, std::string& error);
void place_contact_shadow_camera(ecs::World& world, const ContactShadowScene& scene, float orbit_rad = 0.0f);

}  // namespace jage::renderer
