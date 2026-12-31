// source: own, manual 15 "Light cookies"

// The dark room of the light cookies and IES profiles (manual 15), for `jage lights`, the probes and the tests.
#pragma once

#include <string>

#include "jage/assets/image.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

// Quadrants: 1 top left, 0 top right, 128/255 bottom left, 64/255 bottom right. Block: 1 in the middle half, 0 around it.
// Grille: a torch's lens, bright rings around a hot centre behind three bars.
enum class LightCookiePattern : std::uint8_t { Quadrants, Block, Grille };
[[nodiscard]] assets::Image light_cookie_image(LightCookiePattern pattern, std::uint32_t side);
// Uploads a pattern for the caller and binds `asset_id` to it: what a Light's cookie then names.
[[nodiscard]] bool add_light_cookie(Renderer& renderer, std::uint64_t asset_id, LightCookiePattern pattern, std::uint32_t side);

// Ramp: 1 along the aim, falling in a line to 0 at 90 degrees. Compass: 1 along the aim, at 30 degrees 1 towards the light's right,
// 0.5 towards its up, 0.25 towards its left and 0.75 towards its down, 0 from 90 degrees. Downlight: a recessed lamp's ring and cutoff.
enum class LightProfilePattern : std::uint8_t { Ramp, Compass, Downlight };
[[nodiscard]] std::string light_profile_pattern_text(LightProfilePattern pattern);
// Parses a pattern's text for the caller and binds `asset_id` to its table: what a Light's profile then names.
[[nodiscard]] bool add_light_profile(Renderer& renderer, std::uint64_t asset_id, LightProfilePattern pattern);

// A floor and a back wall 8 m ahead, no other light: the torch beside the eye shines along the view; the slab waits below the floor.
struct LightRoom {
    ecs::Entity camera, lamp, slab, environment;
    schema::Vec3 eye{0, 1.6f, 0};
    float wall = -8;  // the back wall's face along z
};
[[nodiscard]] bool build_light_room(Renderer& renderer, ecs::World& world, LightRoom& out, std::string& error);
// The pixel of a world point for the room's camera in a frame of that size.
[[nodiscard]] std::size_t light_room_pixel(const LightRoom& room, const schema::Vec3& point, std::uint32_t width, std::uint32_t height) noexcept;

}  // namespace jage::renderer
